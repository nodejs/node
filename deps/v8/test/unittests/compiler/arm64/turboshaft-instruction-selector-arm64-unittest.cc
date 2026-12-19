// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/machine-type.h"
#include "src/common/globals.h"
#include "src/compiler/backend/instruction-codes.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/objects/objects-inl.h"
#include "test/unittests/compiler/backend/turboshaft-instruction-selector-unittest.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/compiler/wasm-compiler-definitions.h"
#include "src/wasm/value-type.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8::internal::compiler::turboshaft {

template <typename Op>
struct MachInst {
  Op op;
  const char* constructor_name;
  ArchOpcode arch_opcode;
  MachineType machine_type;
};

using MachInst1 = MachInst<TSUnop>;
using MachInst2 = MachInst<TSBinop>;

template <typename T>
std::ostream& operator<<(std::ostream& os, const MachInst<T>& mi) {
  return os << mi.constructor_name;
}

struct Shift {
  MachInst2 mi;
  AddressingMode mode;
};

std::ostream& operator<<(std::ostream& os, const Shift& shift) {
  return os << shift.mi;
}

// Helper to build Int32Constant or Int64Constant depending on the given
// machine type.
OpIndex BuildConstant(TurboshaftInstructionSelectorTest::StreamBuilder* m,
                      MachineType type, int64_t value) {
  switch (type.representation()) {
    case MachineRepresentation::kWord32:
      return m->Int32Constant(static_cast<int32_t>(value));

    case MachineRepresentation::kWord64:
      return m->Int64Constant(value);

    default:
      UNIMPLEMENTED();
  }
}

// ARM64 logical instructions.
const MachInst2 kLogicalInstructions[] = {
    {TSBinop::kWord32BitwiseAnd, "Word32BitwiseAnd", kArm64And32,
     MachineType::Int32()},
    {TSBinop::kWord64BitwiseAnd, "Word64BitwiseAnd", kArm64And,
     MachineType::Int64()},
    {TSBinop::kWord32BitwiseOr, "Word32BitwiseOr", kArm64Or32,
     MachineType::Int32()},
    {TSBinop::kWord64BitwiseOr, "Word64BitwiseOr", kArm64Or,
     MachineType::Int64()},
    {TSBinop::kWord32BitwiseXor, "Word32BitwiseXor", kArm64Eor32,
     MachineType::Int32()},
    {TSBinop::kWord64BitwiseXor, "Word64BitwiseXor", kArm64Eor,
     MachineType::Int64()}};

// ARM64 logical immediates: contiguous set bits, rotated about a power of two
// sized block. The block is then duplicated across the word. Below is a random
// subset of the 32-bit immediates.
const uint32_t kLogical32Immediates[] = {
    0x00000002, 0x00000003, 0x00000070, 0x00000080, 0x00000100, 0x000001C0,
    0x00000300, 0x000007E0, 0x00003FFC, 0x00007FC0, 0x0003C000, 0x0003F000,
    0x0003FFC0, 0x0003FFF8, 0x0007FF00, 0x0007FFE0, 0x000E0000, 0x001E0000,
    0x001FFFFC, 0x003F0000, 0x003F8000, 0x00780000, 0x007FC000, 0x00FF0000,
    0x01800000, 0x01800180, 0x01F801F8, 0x03FE0000, 0x03FFFFC0, 0x03FFFFFC,
    0x06000000, 0x07FC0000, 0x07FFC000, 0x07FFFFC0, 0x07FFFFE0, 0x0FFE0FFE,
    0x0FFFF800, 0x0FFFFFF0, 0x0FFFFFFF, 0x18001800, 0x1F001F00, 0x1F801F80,
    0x30303030, 0x3FF03FF0, 0x3FF83FF8, 0x3FFF0000, 0x3FFF8000, 0x3FFFFFC0,
    0x70007000, 0x7F7F7F7F, 0x7FC00000, 0x7FFFFFC0, 0x8000001F, 0x800001FF,
    0x81818181, 0x9FFF9FFF, 0xC00007FF, 0xC0FFFFFF, 0xDDDDDDDD, 0xE00001FF,
    0xE00003FF, 0xE007FFFF, 0xEFFFEFFF, 0xF000003F, 0xF001F001, 0xF3FFF3FF,
    0xF800001F, 0xF80FFFFF, 0xF87FF87F, 0xFBFBFBFB, 0xFC00001F, 0xFC0000FF,
    0xFC0001FF, 0xFC03FC03, 0xFE0001FF, 0xFF000001, 0xFF03FF03, 0xFF800000,
    0xFF800FFF, 0xFF801FFF, 0xFF87FFFF, 0xFFC0003F, 0xFFC007FF, 0xFFCFFFCF,
    0xFFE00003, 0xFFE1FFFF, 0xFFF0001F, 0xFFF07FFF, 0xFFF80007, 0xFFF87FFF,
    0xFFFC00FF, 0xFFFE07FF, 0xFFFF00FF, 0xFFFFC001, 0xFFFFF007, 0xFFFFF3FF,
    0xFFFFF807, 0xFFFFF9FF, 0xFFFFFC0F, 0xFFFFFEFF};

// Random subset of 64-bit logical immediates.
const uint64_t kLogical64Immediates[] = {
    0x0000000000000001, 0x0000000000000002, 0x0000000000000003,
    0x0000000000000070, 0x0000000000000080, 0x0000000000000100,
    0x00000000000001C0, 0x0000000000000300, 0x0000000000000600,
    0x00000000000007E0, 0x0000000000003FFC, 0x0000000000007FC0,
    0x0000000600000000, 0x0000003FFFFFFFFC, 0x000000F000000000,
    0x000001F800000000, 0x0003FC0000000000, 0x0003FC000003FC00,
    0x0003FFFFFFC00000, 0x0003FFFFFFFFFFC0, 0x0006000000060000,
    0x003FFFFFFFFC0000, 0x0180018001800180, 0x01F801F801F801F8,
    0x0600000000000000, 0x1000000010000000, 0x1000100010001000,
    0x1010101010101010, 0x1111111111111111, 0x1F001F001F001F00,
    0x1F1F1F1F1F1F1F1F, 0x1FFFFFFFFFFFFFFE, 0x3FFC3FFC3FFC3FFC,
    0x5555555555555555, 0x7F7F7F7F7F7F7F7F, 0x8000000000000000,
    0x8000001F8000001F, 0x8181818181818181, 0x9999999999999999,
    0x9FFF9FFF9FFF9FFF, 0xAAAAAAAAAAAAAAAA, 0xDDDDDDDDDDDDDDDD,
    0xE0000000000001FF, 0xF800000000000000, 0xF8000000000001FF,
    0xF807F807F807F807, 0xFEFEFEFEFEFEFEFE, 0xFFFEFFFEFFFEFFFE,
    0xFFFFF807FFFFF807, 0xFFFFF9FFFFFFF9FF, 0xFFFFFC0FFFFFFC0F,
    0xFFFFFC0FFFFFFFFF, 0xFFFFFEFFFFFFFEFF, 0xFFFFFEFFFFFFFFFF,
    0xFFFFFF8000000000, 0xFFFFFFFEFFFFFFFE, 0xFFFFFFFFEFFFFFFF,
    0xFFFFFFFFF9FFFFFF, 0xFFFFFFFFFF800000, 0xFFFFFFFFFFFFC0FF,
    0xFFFFFFFFFFFFFFFE};

// ARM64 arithmetic instructions.
struct AddSub {
  MachInst2 mi;
};

std::ostream& operator<<(std::ostream& os, const AddSub& op) {
  return os << op.mi;
}

const AddSub kAddSubInstructions[] = {
    {{TSBinop::kWord32Add, "Word32Add", kArm64Add32, MachineType::Int32()}},
    {{TSBinop::kWord64Add, "Word64Add", kArm64Add, MachineType::Int64()}},
    {{TSBinop::kWord32Sub, "Int32Sub", kArm64Sub32, MachineType::Int32()}},
    {{TSBinop::kWord64Sub, "Word64Sub", kArm64Sub, MachineType::Int64()}}};

// ARM64 Add/Sub immediates: 12-bit immediate optionally shifted by 12.
// Below is a combination of a random subset and some edge values.
const int32_t kAddSubImmediates[] = {
    0,        1,        69,       493,      599,      701,      719,
    768,      818,      842,      945,      1246,     1286,     1429,
    1669,     2171,     2179,     2182,     2254,     2334,     2338,
    2343,     2396,     2449,     2610,     2732,     2855,     2876,
    2944,     3377,     3458,     3475,     3476,     3540,     3574,
    3601,     3813,     3871,     3917,     4095,     4096,     16384,
    364544,   462848,   970752,   1523712,  1863680,  2363392,  3219456,
    3280896,  4247552,  4526080,  4575232,  4960256,  5505024,  5894144,
    6004736,  6193152,  6385664,  6795264,  7114752,  7233536,  7348224,
    7499776,  7573504,  7729152,  8634368,  8937472,  9465856,  10354688,
    10682368, 11059200, 11460608, 13168640, 13176832, 14336000, 15028224,
    15597568, 15892480, 16773120};

static const std::array<int32_t, 20> kLoadStoreImmediates8 = {
    -256, -255, -3,  -2,   -1,   0,    1,    2,    3,    255,
    256,  257,  258, 1000, 1001, 2121, 2442, 4093, 4094, 4095};

static const std::array<int32_t, 20> kLoadStoreImmediates16 = {
    -256, -255, -3,  -2,   -1,   0,    1,    2,    3,    255,
    256,  258,  260, 4096, 4098, 4100, 4242, 6786, 8188, 8190};

static const std::array<int32_t, 20> kLoadStoreImmediates32 = {
    -256, -255, -3,   -2,   -1,   0,    1,    2,    3,     255,
    256,  260,  4096, 4100, 8192, 8196, 3276, 3280, 16376, 16380};

static const std::array<int32_t, 20> kLoadStoreImmediates64 = {
    -256, -255, -3,   -2,   -1,   0,    1,     2,     3,     255,
    256,  264,  4096, 4104, 8192, 8200, 16384, 16392, 32752, 32760};

// ARM64 flag setting data processing instructions.
const MachInst2 kDPFlagSetInstructions[] = {
    {TSBinop::kWord32BitwiseAnd, "Word32BitwiseAnd", kArm64Tst32,
     MachineType::Int32()},
    {TSBinop::kWord32Add, "Word32Add", kArm64Cmn32, MachineType::Int32()},
    {TSBinop::kWord32Sub, "Int32Sub", kArm64Cmp32, MachineType::Int32()},
    {TSBinop::kWord64BitwiseAnd, "Word64BitwiseAnd", kArm64Tst32,
     MachineType::Int64()}};

// ARM64 arithmetic with overflow instructions.
const MachInst2 kOvfAddSubInstructions[] = {
    {TSBinop::kInt32AddCheckOverflow, "Int32AddWithOverflow", kArm64Add32,
     MachineType::Int32()},
    {TSBinop::kInt32SubCheckOverflow, "Int32SubWithOverflow", kArm64Sub32,
     MachineType::Int32()},
    {TSBinop::kInt64AddCheckOverflow, "Int64AddWithOverflow", kArm64Add,
     MachineType::Int64()},
    {TSBinop::kInt64SubCheckOverflow, "Int64SubWithOverflow", kArm64Sub,
     MachineType::Int64()}};

// ARM64 shift instructions.
const Shift kShiftInstructions[] = {
    {{TSBinop::kWord32ShiftLeft, "Word32ShiftLeft", kArm64Lsl32,
      MachineType::Int32()},
     kMode_Operand2_R_LSL_I},
    {{TSBinop::kWord64ShiftLeft, "Word64ShiftLeft", kArm64Lsl,
      MachineType::Int64()},
     kMode_Operand2_R_LSL_I},
    {{TSBinop::kWord32ShiftRightLogical, "Word32ShiftRightLogical", kArm64Lsr32,
      MachineType::Int32()},
     kMode_Operand2_R_LSR_I},
    {{TSBinop::kWord64ShiftRightLogical, "Word64ShiftRightLogical", kArm64Lsr,
      MachineType::Int64()},
     kMode_Operand2_R_LSR_I},
    {{TSBinop::kWord32ShiftRightArithmetic, "Word32ShiftRightArithmetic",
      kArm64Asr32, MachineType::Int32()},
     kMode_Operand2_R_ASR_I},
    {{TSBinop::kWord64ShiftRightArithmetic, "Word64ShiftRightArithmetic",
      kArm64Asr, MachineType::Int64()},
     kMode_Operand2_R_ASR_I},
    {{TSBinop::kWord32RotateRight, "Word32Ror", kArm64Ror32,
      MachineType::Int32()},
     kMode_Operand2_R_ROR_I},
    {{TSBinop::kWord64RotateRight, "Word64Ror", kArm64Ror,
      MachineType::Int64()},
     kMode_Operand2_R_ROR_I}};

// ARM64 Mul/Div instructions.
const MachInst2 kMulDivInstructions[] = {
    {TSBinop::kWord32Mul, "Word32Mul", kArm64Mul32, MachineType::Int32()},
    {TSBinop::kWord64Mul, "Word64Mul", kArm64Mul, MachineType::Int64()},
    {TSBinop::kInt32Div, "Int32Div", kArm64Idiv32, MachineType::Int32()},
    {TSBinop::kInt64Div, "Int64Div", kArm64Idiv, MachineType::Int64()},
    {TSBinop::kUint32Div, "Uint32Div", kArm64Udiv32, MachineType::Int32()},
    {TSBinop::kUint64Div, "Uint64Div", kArm64Udiv, MachineType::Int64()}};

// ARM64 FP arithmetic instructions.
const MachInst2 kFPArithInstructions[] = {
    {TSBinop::kFloat64Add, "Float64Add", kArm64Float64Add,
     MachineType::Float64()},
    {TSBinop::kFloat64Sub, "Float64Sub", kArm64Float64Sub,
     MachineType::Float64()},
    {TSBinop::kFloat64Mul, "Float64Mul", kArm64Float64Mul,
     MachineType::Float64()},
    {TSBinop::kFloat64Div, "Float64Div", kArm64Float64Div,
     MachineType::Float64()}};

struct FPCmp {
  MachInst2 mi;
  FlagsCondition cond;
  FlagsCondition commuted_cond;
};

std::ostream& operator<<(std::ostream& os, const FPCmp& cmp) {
  return os << cmp.mi;
}

// ARM64 FP comparison instructions.
const FPCmp kFPCmpInstructions[] = {
    {{TSBinop::kFloat64Equal, "Float64Equal", kArm64Float64Cmp,
      MachineType::Float64()},
     kEqual,
     kEqual},
    {{TSBinop::kFloat64LessThan, "Float64LessThan", kArm64Float64Cmp,
      MachineType::Float64()},
     kFloatLessThan,
     kFloatGreaterThan},
    {{TSBinop::kFloat64LessThanOrEqual, "Float64LessThanOrEqual",
      kArm64Float64Cmp, MachineType::Float64()},
     kFloatLessThanOrEqual,
     kFloatGreaterThanOrEqual},
    {{TSBinop::kFloat32Equal, "Float32Equal", kArm64Float32Cmp,
      MachineType::Float32()},
     kEqual,
     kEqual},
    {{TSBinop::kFloat32LessThan, "Float32LessThan", kArm64Float32Cmp,
      MachineType::Float32()},
     kFloatLessThan,
     kFloatGreaterThan},
    {{TSBinop::kFloat32LessThanOrEqual, "Float32LessThanOrEqual",
      kArm64Float32Cmp, MachineType::Float32()},
     kFloatLessThanOrEqual,
     kFloatGreaterThanOrEqual}};

struct Conversion {
  // The machine_type field in MachInst1 represents the destination type.
  MachInst1 mi;
  MachineType src_machine_type;
};

std::ostream& operator<<(std::ostream& os, const Conversion& conv) {
  return os << conv.mi;
}

// ARM64 type conversion instructions.
const Conversion kConversionInstructions[] = {
    {{TSUnop::kChangeFloat32ToFloat64, "ChangeFloat32ToFloat64",
      kArm64Float32ToFloat64, MachineType::Float64()},
     MachineType::Float32()},
    {{TSUnop::kTruncateFloat64ToFloat32, "TruncateFloat64ToFloat32",
      kArm64Float64ToFloat32, MachineType::Float32()},
     MachineType::Float64()},
    {{TSUnop::kChangeInt32ToInt64, "ChangeInt32ToInt64", kArm64Sxtw,
      MachineType::Int64()},
     MachineType::Int32()},
    {{TSUnop::kChangeUint32ToUint64, "ChangeUint32ToUint64", kArm64Mov32,
      MachineType::Uint64()},
     MachineType::Uint32()},
    {{TSUnop::kTruncateWord64ToWord32, "TruncateWord64ToWord32", kArchNop,
      MachineType::Int32()},
     MachineType::Int64()},
    {{TSUnop::kChangeInt32ToFloat64, "ChangeInt32ToFloat64",
      kArm64Int32ToFloat64, MachineType::Float64()},
     MachineType::Int32()},
    {{TSUnop::kChangeUint32ToFloat64, "ChangeUint32ToFloat64",
      kArm64Uint32ToFloat64, MachineType::Float64()},
     MachineType::Uint32()},
    {{TSUnop::kReversibleFloat64ToInt32, "ReversibleFloat64ToInt32",
      kArm64Float64ToInt32, MachineType::Int32()},
     MachineType::Float64()},
    {{TSUnop::kReversibleFloat64ToUint32, "ReversibleFloat64ToUint32",
      kArm64Float64ToUint32, MachineType::Uint32()},
     MachineType::Float64()}};

// ARM64 instructions that clear the top 32 bits of the destination.
const MachInst2 kCanElideChangeUint32ToUint64[] = {
    {TSBinop::kWord32BitwiseAnd, "Word32BitwisAnd", kArm64And32,
     MachineType::Uint32()},
    {TSBinop::kWord32BitwiseOr, "Word32BitwisOr", kArm64Or32,
     MachineType::Uint32()},
    {TSBinop::kWord32BitwiseXor, "Word32BitwisXor", kArm64Eor32,
     MachineType::Uint32()},
    {TSBinop::kWord32ShiftLeft, "Word32ShiftLeft", kArm64Lsl32,
     MachineType::Uint32()},
    {TSBinop::kWord32ShiftRightLogical, "Word32ShiftRightLogical", kArm64Lsr32,
     MachineType::Uint32()},
    {TSBinop::kWord32ShiftRightArithmetic, "Word32ShiftRightArithmetic",
     kArm64Asr32, MachineType::Uint32()},
    {TSBinop::kWord32RotateRight, "Word32RotateRight", kArm64Ror32,
     MachineType::Uint32()},
    {TSBinop::kWord32Equal, "Word32Equal", kArm64Cmp32, MachineType::Uint32()},
    {TSBinop::kWord32Add, "Word32Add", kArm64Add32, MachineType::Int32()},
    {TSBinop::kWord32Sub, "Word32Sub", kArm64Sub32, MachineType::Int32()},
    {TSBinop::kWord32Mul, "Word32Mul", kArm64Mul32, MachineType::Int32()},
    {TSBinop::kInt32Div, "Int32Div", kArm64Idiv32, MachineType::Int32()},
    {TSBinop::kInt32Mod, "Int32Mod", kArm64Imod32, MachineType::Int32()},
    {TSBinop::kInt32LessThan, "Int32LessThan", kArm64Cmp32,
     MachineType::Int32()},
    {TSBinop::kInt32LessThanOrEqual, "Int32LessThanOrEqual", kArm64Cmp32,
     MachineType::Int32()},
    {TSBinop::kUint32Div, "Uint32Div", kArm64Udiv32, MachineType::Uint32()},
    {TSBinop::kUint32LessThan, "Uint32LessThan", kArm64Cmp32,
     MachineType::Uint32()},
    {TSBinop::kUint32LessThanOrEqual, "Uint32LessThanOrEqual", kArm64Cmp32,
     MachineType::Uint32()},
    {TSBinop::kUint32Mod, "Uint32Mod", kArm64Umod32, MachineType::Uint32()},
};
const MachInst2 kCanElideChangeUint32ToUint64MultiOutput[] = {
    {TSBinop::kInt32AddCheckOverflow, "Int32AddCheckOverflow", kArm64Add32,
     MachineType::Int32()},
    {TSBinop::kInt32SubCheckOverflow, "Int32SubCheckOverflow", kArm64Sub32,
     MachineType::Int32()},
};

// -----------------------------------------------------------------------------
// Logical instructions.

using TurboshaftInstructionSelectorLogicalTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorLogicalTest, Parameter) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(m.Emit(dpi.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorLogicalTest, Immediate) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  if (type == MachineType::Int32()) {
    // Immediate on the right.
    TRACED_FOREACH(int32_t, imm, kLogical32Immediates) {
      StreamBuilder m(this, type, type);
      m.Return(m.Emit(dpi.op, m.Parameter(0), m.Int32Constant(imm)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
      ASSERT_EQ(2U, s[0]->InputCount());
      EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
      EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }

    // Immediate on the left; all logical ops should commute.
    TRACED_FOREACH(int32_t, imm, kLogical32Immediates) {
      StreamBuilder m(this, type, type);
      m.Return(m.Emit(dpi.op, m.Int32Constant(imm), m.Parameter(0)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
      ASSERT_EQ(2U, s[0]->InputCount());
      EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
      EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  } else if (type == MachineType::Int64()) {
    // Immediate on the right.
    TRACED_FOREACH(int64_t, imm, kLogical64Immediates) {
      StreamBuilder m(this, type, type);
      m.Return(m.Emit(dpi.op, m.Parameter(0), m.Int64Constant(imm)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
      ASSERT_EQ(2U, s[0]->InputCount());
      EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
      EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }

    // Immediate on the left; all logical ops should commute.
    TRACED_FOREACH(int64_t, imm, kLogical64Immediates) {
      StreamBuilder m(this, type, type);
      m.Return(m.Emit(dpi.op, m.Int64Constant(imm), m.Parameter(0)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
      ASSERT_EQ(2U, s[0]->InputCount());
      EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
      EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
}

TEST_P(TurboshaftInstructionSelectorLogicalTest, ShiftByImmediate) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  TRACED_FOREACH(Shift, shift, kShiftInstructions) {
    // Only test 64-bit shifted operands with 64-bit instructions.
    if (shift.mi.machine_type != type) continue;

    TRACED_FORRANGE(int, imm, 0, ((type == MachineType::Int32()) ? 31 : 63)) {
      StreamBuilder m(this, type, type, type);
      m.Return(
          m.Emit(dpi.op, m.Parameter(0),
                 m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm))));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }

    TRACED_FORRANGE(int, imm, 0, ((type == MachineType::Int32()) ? 31 : 63)) {
      StreamBuilder m(this, type, type, type);
      m.Return(m.Emit(dpi.op,
                      m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm)),
                      m.Parameter(0)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorLogicalTest,
                         ::testing::ValuesIn(kLogicalInstructions));

// -----------------------------------------------------------------------------
// Add and Sub instructions.

using TurboshaftInstructionSelectorAddSubTest =
    TurboshaftInstructionSelectorTestWithParam<AddSub>;

TEST_P(TurboshaftInstructionSelectorAddSubTest, Parameter) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(m.Emit(dpi.mi.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, ImmediateOnRight) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, type, type);
    m.Return(m.Emit(dpi.mi.op, m.Parameter(0), BuildConstant(&m, type, imm)));
    Stream s = m.Build();
    if (imm == 0) {
      ASSERT_EQ(0U, s.size());
      continue;
    }
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, NegImmediateOnRight) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    if (imm == 0) continue;
    StreamBuilder m(this, type, type);
    m.Return(m.Emit(dpi.mi.op, m.Parameter(0), BuildConstant(&m, type, -imm)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-imm, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, ShiftByImmediateOnRight) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  TRACED_FOREACH(Shift, shift, kShiftInstructions) {
    // Only test 64-bit shifted operands with 64-bit instructions.
    if (shift.mi.machine_type != type) continue;

    if ((shift.mi.arch_opcode == kArm64Ror32) ||
        (shift.mi.arch_opcode == kArm64Ror)) {
      // Not supported by add/sub instructions.
      continue;
    }

    TRACED_FORRANGE(int, imm, 0, ((type == MachineType::Int32()) ? 31 : 63)) {
      StreamBuilder m(this, type, type, type);
      m.Return(
          m.Emit(dpi.mi.op, m.Parameter(0),
                 m.Emit(shift.mi.op, m.Parameter(1), m.Word32Constant(imm))));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
}

OpIndex SignExtendAndEmit(TurboshaftInstructionSelectorTest::StreamBuilder& m,
                          MachineType type, TSBinop op, OpIndex left,
                          OpIndex right) {
  RegisterRepresentation rep = RegisterRepresentation::FromMachineType(type);
  if (rep == RegisterRepresentation::Word32()) {
    return m.Emit(op, left, right);
  }
  auto left_rep = m.output_graph().Get(left).outputs_rep();
  auto right_rep = m.output_graph().Get(right).outputs_rep();
  DCHECK_EQ(1U, left_rep.size());
  DCHECK_EQ(1U, right_rep.size());
  if (left_rep[0] == RegisterRepresentation::Word32()) {
    left = m.ChangeInt32ToInt64(left);
  }
  if (right_rep[0] == RegisterRepresentation::Word32()) {
    right = m.ChangeInt32ToInt64(right);
  }
  return m.Emit(op, left, right);
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, UnsignedExtendByte) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(SignExtendAndEmit(
      m, type, dpi.mi.op, m.Parameter(0),
      m.Word32BitwiseAnd(m.Parameter(1, RegisterRepresentation::Word32()),
                         m.Int32Constant(0xFF))));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_UXTB, s[0]->addressing_mode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, UnsignedExtendHalfword) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(SignExtendAndEmit(
      m, type, dpi.mi.op, m.Parameter(0),
      m.Word32BitwiseAnd(m.Parameter(1, RegisterRepresentation::Word32()),
                         m.Int32Constant(0xFFFF))));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_UXTH, s[0]->addressing_mode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, SignedExtendByte) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(SignExtendAndEmit(
      m, type, dpi.mi.op, m.Parameter(0),
      m.Word32ShiftRightArithmetic(
          m.Word32ShiftLeft(m.Parameter(1, RegisterRepresentation::Word32()),
                            m.Int32Constant(24)),
          m.Int32Constant(24))));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, SignedExtendHalfword) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(SignExtendAndEmit(
      m, type, dpi.mi.op, m.Parameter(0),
      m.Word32ShiftRightArithmetic(
          m.Word32ShiftLeft(m.Parameter(1, RegisterRepresentation::Word32()),
                            m.Int32Constant(16)),
          m.Int32Constant(16))));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_SXTH, s[0]->addressing_mode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, SignedExtendWord) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  if (type != MachineType::Int64()) return;
  StreamBuilder m(this, type, type, MachineType::Int32());
  m.Return(
      m.Emit(dpi.mi.op, m.Parameter(0), m.ChangeInt32ToInt64(m.Parameter(1))));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_SXTW, s[0]->addressing_mode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest, UnsignedExtendWord) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  if (type != MachineType::Int64()) return;
  StreamBuilder m(this, type, type, MachineType::Uint32());
  OpIndex index = m.Parameter(1);
  m.Return(m.Emit(dpi.mi.op, m.Parameter(0), m.ChangeUint32ToUint64(index)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_UXTW, s[0]->addressing_mode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(index), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorAddSubTest,
       UnsignedExtendWordOfZeroExtendedValue) {
  const AddSub dpi = GetParam();
  const MachineType type = dpi.mi.machine_type;
  if (type != MachineType::Int64()) return;
  StreamBuilder m(this, type, type, MachineType::Uint32(),
                  MachineType::Uint32());
  // A 32-bit add clears the upper half of its result, so the extension emits
  // no code and there is nothing to fold.
  m.Return(m.Emit(
      dpi.mi.op, m.Parameter(0),
      m.ChangeUint32ToUint64(m.Word32Add(m.Parameter(1), m.Parameter(2)))));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
  EXPECT_EQ(dpi.mi.arch_opcode, s[1]->arch_opcode());
  EXPECT_EQ(kMode_None, s[1]->addressing_mode());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorAddSubTest,
                         ::testing::ValuesIn(kAddSubInstructions));

TEST_F(TurboshaftInstructionSelectorTest, AddImmediateOnLeft) {
  // 32-bit add.
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Add(m.Int32Constant(imm), m.Parameter(0)));
    Stream s = m.Build();
    if (imm == 0) {
      ASSERT_EQ(0U, s.size());
      continue;
    }
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  // 64-bit add.
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(m.Word64Add(m.Int64Constant(imm), m.Parameter(0)));
    Stream s = m.Build();
    if (imm == 0) {
      ASSERT_EQ(0U, s.size());
      continue;
    }
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, SubZeroOnLeft) {
  {
    // 32-bit subtract.
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(m.Word32Sub(m.Int32Constant(0), m.Parameter(0)));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sub32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE(s[0]->InputAt(0)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    // 64-bit subtract.
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Sub(m.Int64Constant(0), m.Parameter(0)));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sub, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE(s[0]->InputAt(0)->IsImmediate());
    EXPECT_EQ(0, s.ToInt64(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, SubZeroOnLeftWithShift) {
  TRACED_FOREACH(Shift, shift, kShiftInstructions) {
    {
      // Test 32-bit operations. Ignore ROR shifts, as subtract does not
      // support them.
      if ((shift.mi.machine_type != MachineType::Int32()) ||
          (shift.mi.arch_opcode == kArm64Ror32) ||
          (shift.mi.arch_opcode == kArm64Ror))
        continue;

      TRACED_FORRANGE(int, imm, -32, 63) {
        StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                        MachineType::Int32());
        m.Return(m.Word32Sub(
            m.Int32Constant(0),
            m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm))));
        Stream s = m.Build();

        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(kArm64Sub32, s[0]->arch_opcode());
        ASSERT_EQ(3U, s[0]->InputCount());
        EXPECT_TRUE(s[0]->InputAt(0)->IsImmediate());
        EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(0)));
        EXPECT_EQ(shift.mode, s[0]->addressing_mode());
        EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt32(s[0]->InputAt(2)));
        EXPECT_EQ(1U, s[0]->OutputCount());
      }
    }
    {
      // Test 64-bit operations. Ignore ROR shifts, as subtract does not
      // support them.
      if ((shift.mi.machine_type != MachineType::Int64()) ||
          (shift.mi.arch_opcode == kArm64Ror32) ||
          (shift.mi.arch_opcode == kArm64Ror))
        continue;

      TRACED_FORRANGE(int, imm, -32, 127) {
        StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                        MachineType::Int64());
        m.Return(m.Word64Sub(
            m.Int64Constant(0),
            m.Emit(shift.mi.op, m.Parameter(1), m.Int64Constant(imm))));
        Stream s = m.Build();

        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(kArm64Sub, s[0]->arch_opcode());
        ASSERT_EQ(3U, s[0]->InputCount());
        EXPECT_TRUE(s[0]->InputAt(0)->IsImmediate());
        EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(0)));
        EXPECT_EQ(shift.mode, s[0]->addressing_mode());
        EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt32(s[0]->InputAt(2)));
        EXPECT_EQ(1U, s[0]->OutputCount());
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddNegImmediateOnLeft) {
  // 32-bit add.
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    if (imm == 0) continue;
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Add(m.Int32Constant(-imm), m.Parameter(0)));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  // 64-bit add.
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    if (imm == 0) continue;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(m.Word64Add(m.Int64Constant(-imm), m.Parameter(0)));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-imm, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddShiftByImmediateOnLeft) {
  // 32-bit add.
  TRACED_FOREACH(Shift, shift, kShiftInstructions) {
    // Only test relevant shifted operands.
    if (shift.mi.machine_type != MachineType::Int32()) continue;
    if (shift.mi.arch_opcode == kArm64Ror32) continue;

    // The available shift operand range is `0 <= imm < 32`, but we also test
    // that immediates outside this range are handled properly (modulo-32).
    TRACED_FORRANGE(int, imm, -32, 63) {
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                      MachineType::Int32());
      m.Return(
          m.Word32Add(m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm)),
                      m.Parameter(0)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt64(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }

  // 64-bit add.
  TRACED_FOREACH(Shift, shift, kShiftInstructions) {
    // Only test relevant shifted operands.
    if (shift.mi.machine_type != MachineType::Int64()) continue;
    if (shift.mi.arch_opcode == kArm64Ror) continue;

    // The available shift operand range is `0 <= imm < 64`, but we also test
    // that immediates outside this range are handled properly (modulo-64).
    TRACED_FORRANGE(int, imm, -64, 127) {
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                      MachineType::Int64());
      m.Return(
          m.Word64Add(m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm)),
                      m.Parameter(0)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt64(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddUnsignedExtendByteOnLeft) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(
        m.Word32Add(m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(0xFF)),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32(),
                    MachineType::Int64());
    m.Return(m.Word64Add(m.ChangeInt32ToInt64(m.Word32BitwiseAnd(
                             m.Parameter(0), m.Int32Constant(0xFF))),
                         m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddUnsignedExtendHalfwordOnLeft) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(
        m.Word32Add(m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(0xFFFF)),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32(),
                    MachineType::Int64());
    m.Return(m.Word64Add(m.ChangeInt32ToInt64(m.Word32BitwiseAnd(
                             m.Parameter(0), m.Int32Constant(0xFFFF))),
                         m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddSignedExtendByteOnLeft) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(
        m.Word32Add(m.Word32ShiftRightArithmetic(
                        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(24)),
                        m.Int32Constant(24)),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32(),
                    MachineType::Int64());
    m.Return(
        m.Word64Add(m.ChangeInt32ToInt64(m.Word32ShiftRightArithmetic(
                        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(24)),
                        m.Int32Constant(24))),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddSignedExtendHalfwordOnLeft) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(
        m.Word32Add(m.Word32ShiftRightArithmetic(
                        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(16)),
                        m.Int32Constant(16)),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32(),
                    MachineType::Int64());
    m.Return(
        m.Word64Add(m.ChangeInt32ToInt64(m.Word32ShiftRightArithmetic(
                        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(16)),
                        m.Int32Constant(16))),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

#if V8_ENABLE_WEBASSEMBLY
enum PairwiseAddSide { LEFT, RIGHT };

std::ostream& operator<<(std::ostream& os, const PairwiseAddSide& side) {
  switch (side) {
    case LEFT:
      return os << "LEFT";
    case RIGHT:
      return os << "RIGHT";
  }
}

struct AddWithPairwiseAddSideAndWidth {
  PairwiseAddSide side;
  int32_t width;
  bool isSigned;
};

std::ostream& operator<<(std::ostream& os,
                         const AddWithPairwiseAddSideAndWidth& sw) {
  return os << "{ side: " << sw.side << ", width: " << sw.width
            << ", isSigned: " << sw.isSigned << " }";
}

using TurboshaftInstructionSelectorAddWithPairwiseAddTest =
    TurboshaftInstructionSelectorTestWithParam<AddWithPairwiseAddSideAndWidth>;

TEST_P(TurboshaftInstructionSelectorAddWithPairwiseAddTest,
       AddWithPairwiseAdd) {
  AddWithPairwiseAddSideAndWidth params = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder m(this, type, type, type, type);

  OpIndex x = m.Parameter(0);
  OpIndex y = m.Parameter(1);
  OpIndex pairwiseAdd;
  if (params.width == 32 && params.isSigned) {
    pairwiseAdd = m.I32x4ExtAddPairwiseI16x8S(x);
  } else if (params.width == 16 && params.isSigned) {
    pairwiseAdd = m.I16x8ExtAddPairwiseI8x16S(x);
  } else if (params.width == 32 && !params.isSigned) {
    pairwiseAdd = m.I32x4ExtAddPairwiseI16x8U(x);
  } else {
    pairwiseAdd = m.I16x8ExtAddPairwiseI8x16U(x);
  }

  OpIndex add;
  if (params.width == 32) {
    add = params.side == LEFT ? m.I32x4Add(pairwiseAdd, y)
                              : m.I32x4Add(y, pairwiseAdd);
  } else {
    add = params.side == LEFT ? m.I16x8Add(pairwiseAdd, y)
                              : m.I16x8Add(y, pairwiseAdd);
  }

  m.Return(add);
  Stream s = m.Build();

  // Should be fused to Sadalp/Uadalp
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(params.isSigned ? kArm64Sadalp : kArm64Uadalp, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

const AddWithPairwiseAddSideAndWidth kAddWithPairAddTestCases[] = {
    {LEFT, 16, true},  {RIGHT, 16, true}, {LEFT, 32, true},
    {RIGHT, 32, true}, {LEFT, 16, false}, {RIGHT, 16, false},
    {LEFT, 32, false}, {RIGHT, 32, false}};

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorAddWithPairwiseAddTest,
                         ::testing::ValuesIn(kAddWithPairAddTestCases));
#endif  // V8_ENABLE_WEBASSEMBLY

// -----------------------------------------------------------------------------
// Data processing controlled branches.

using TurboshaftInstructionSelectorDPFlagSetTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorDPFlagSetTest, BranchWithParameters) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  Block *a = m.NewBlock(), *b = m.NewBlock();
  OpIndex cond = m.Emit(dpi.op, m.Parameter(0), m.Parameter(1));
  if (type == MachineType::Int64()) cond = m.TruncateWord64ToWord32(cond);
  m.Branch(V<Word32>::Cast(cond), a, b);
  m.Bind(a);
  m.Return(m.Int32Constant(1));
  m.Bind(b);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorDPFlagSetTest,
                         ::testing::ValuesIn(kDPFlagSetInstructions));

TEST_F(TurboshaftInstructionSelectorTest, Word32AndBranchWithImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kLogical32Immediates) {
    // Skip the cases where the instruction selector would use tbz/tbnz.
    if (base::bits::CountPopulation(static_cast<uint32_t>(imm)) == 1) continue;

    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(imm)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64AndBranchWithImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kLogical32Immediates) {
    // Skip the cases where the instruction selector would use tbz/tbnz.
    if (base::bits::CountPopulation(static_cast<uint32_t>(imm)) == 1) continue;

    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.TruncateWord64ToWord32(
                 m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(imm))),
             a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddBranchWithImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32Add(m.Parameter(0), m.Int32Constant(imm)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ((imm == 0) ? kArm64CompareAndBranch32 : kArm64Cmn32,
              s[0]->arch_opcode());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, SubBranchWithImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32Sub(m.Parameter(0), m.Int32Constant(imm)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ((imm == 0) ? kArm64CompareAndBranch32 : kArm64Cmp32,
              s[0]->arch_opcode());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32AndBranchWithImmediateOnLeft) {
  TRACED_FOREACH(int32_t, imm, kLogical32Immediates) {
    // Skip the cases where the instruction selector would use tbz/tbnz.
    if (base::bits::CountPopulation(static_cast<uint32_t>(imm)) == 1) continue;

    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32BitwiseAnd(m.Int32Constant(imm), m.Parameter(0)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    ASSERT_LE(1U, s[0]->InputCount());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64AndBranchWithImmediateOnLeft) {
  TRACED_FOREACH(int32_t, imm, kLogical32Immediates) {
    // Skip the cases where the instruction selector would use tbz/tbnz.
    if (base::bits::CountPopulation(static_cast<uint32_t>(imm)) == 1) continue;

    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.TruncateWord64ToWord32(
                 m.Word64BitwiseAnd(m.Int64Constant(imm), m.Parameter(0))),
             a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    ASSERT_LE(1U, s[0]->InputCount());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, AddBranchWithImmediateOnLeft) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32Add(m.Int32Constant(imm), m.Parameter(0)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ((imm == 0) ? kArm64CompareAndBranch32 : kArm64Cmn32,
              s[0]->arch_opcode());
    ASSERT_LE(1U, s[0]->InputCount());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

struct TestAndBranch {
  MachInst<
      std::function<V<Word32>(TurboshaftInstructionSelectorTest::StreamBuilder&,
                              OpIndex, uint64_t mask)>>
      mi;
  FlagsCondition cond;
};

std::ostream& operator<<(std::ostream& os, const TestAndBranch& tb) {
  return os << tb.mi;
}

const TestAndBranch kTestAndBranchMatchers32[] = {
    // Branch on the result of Word32BitwiseAnd directly.
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint32_t mask) -> V<Word32> {
        return m.Word32BitwiseAnd(x, m.Int32Constant(mask));
      },
      "if (x and mask)", kArm64TestAndBranch32, MachineType::Int32()},
     kNotEqual},
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint32_t mask) -> V<Word32> {
        return m.Word32BinaryNot(m.Word32BitwiseAnd(x, m.Int32Constant(mask)));
      },
      "if not (x and mask)", kArm64TestAndBranch32, MachineType::Int32()},
     kEqual},
    // Branch on the result of '(x and mask) == mask'. This tests that a bit is
    // set rather than cleared which is why conditions are inverted.
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint32_t mask) -> V<Word32> {
        return m.Word32Equal(m.Word32BitwiseAnd(x, m.Int32Constant(mask)),
                             m.Int32Constant(mask));
      },
      "if ((x and mask) == mask)", kArm64TestAndBranch32, MachineType::Int32()},
     kNotEqual},
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint32_t mask) -> V<Word32> {
        return m.Word32BinaryNot(
            m.Word32Equal(m.Word32BitwiseAnd(x, m.Int32Constant(mask)),
                          m.Int32Constant(mask)));
      },
      "if ((x and mask) != mask)", kArm64TestAndBranch32, MachineType::Int32()},
     kEqual},
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint32_t mask) -> V<Word32> {
        return m.Word32Equal(m.Int32Constant(mask),
                             m.Word32BitwiseAnd(x, m.Int32Constant(mask)));
      },
      "if (mask == (x and mask))", kArm64TestAndBranch32, MachineType::Int32()},
     kNotEqual},
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint32_t mask) -> V<Word32> {
        return m.Word32BinaryNot(
            m.Word32Equal(m.Int32Constant(mask),
                          m.Word32BitwiseAnd(x, m.Int32Constant(mask))));
      },
      "if (mask != (x and mask))", kArm64TestAndBranch32, MachineType::Int32()},
     kEqual}};

using TurboshaftInstructionSelectorTestAndBranchTest =
    TurboshaftInstructionSelectorTestWithParam<TestAndBranch>;

TEST_P(TurboshaftInstructionSelectorTestAndBranchTest, TestAndBranch32) {
  const TestAndBranch inst = GetParam();
  TRACED_FORRANGE(int, bit, 0, 31) {
    uint32_t mask = 1 << bit;
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(inst.mi.op(m, m.Parameter(0), mask), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(inst.mi.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(inst.cond, s[0]->flags_condition());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(bit, s.ToInt32(s[0]->InputAt(1)));
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorTestAndBranchTest,
                         ::testing::ValuesIn(kTestAndBranchMatchers32));

// TODO(arm64): Add the missing Word32BinaryNot test cases from the 32-bit
// version.
const TestAndBranch kTestAndBranchMatchers64[] = {
    // Branch on the result of Word64BitwiseAnd directly.
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint64_t mask) -> V<Word32> {
        return m.TruncateWord64ToWord32(
            m.Word64BitwiseAnd(x, m.Int64Constant(mask)));
      },
      "if (x and mask)", kArm64TestAndBranch32, MachineType::Int64()},
     kNotEqual},
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint64_t mask) -> V<Word32> {
        return m.Word64Equal(m.Word64BitwiseAnd(x, m.Int64Constant(mask)),
                             m.Int64Constant(0));
      },
      "if not (x and mask)", kArm64TestAndBranch, MachineType::Int64()},
     kEqual},
    // Branch on the result of '(x and mask) == mask'. This tests that a bit is
    // set rather than cleared which is why conditions are inverted.
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint64_t mask) -> V<Word32> {
        return m.Word64Equal(m.Word64BitwiseAnd(x, m.Int64Constant(mask)),
                             m.Int64Constant(mask));
      },
      "if ((x and mask) == mask)", kArm64TestAndBranch, MachineType::Int64()},
     kNotEqual},
    {{[](TurboshaftInstructionSelectorTest::StreamBuilder& m, OpIndex x,
         uint64_t mask) -> V<Word32> {
        return m.Word64Equal(m.Int64Constant(mask),
                             m.Word64BitwiseAnd(x, m.Int64Constant(mask)));
      },
      "if (mask == (x and mask))", kArm64TestAndBranch, MachineType::Int64()},
     kNotEqual}};

using TurboshaftInstructionSelectorTestAndBranchTest64 =
    TurboshaftInstructionSelectorTestWithParam<TestAndBranch>;

TEST_P(TurboshaftInstructionSelectorTestAndBranchTest64, TestAndBranch64) {
  const TestAndBranch inst = GetParam();
  // TRACED_FORRANGE(int, bit, 0, 63) {
  int bit = 0;
  uint64_t mask = uint64_t{1} << bit;
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
  Block *a = m.NewBlock(), *b = m.NewBlock();
  m.Branch(inst.mi.op(m, m.Parameter(0), mask), a, b);
  m.Bind(a);
  m.Return(m.Int64Constant(1));
  m.Bind(b);
  m.Return(m.Int64Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(inst.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(inst.cond, s[0]->flags_condition());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
  EXPECT_EQ(bit, s.ToInt64(s[0]->InputAt(1)));
  // }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorTestAndBranchTest64,
                         ::testing::ValuesIn(kTestAndBranchMatchers64));

TEST_F(TurboshaftInstructionSelectorTest,
       Word64AndBranchWithOneBitMaskOnRight) {
  TRACED_FORRANGE(int, bit, 0, 63) {
    uint64_t mask = uint64_t{1} << bit;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.TruncateWord64ToWord32(
                 m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(mask))),
             a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    // Only bits 0-31 can be encoded as an immediate to tbz/tbnz instructions.
    // For higher bits the bit will never be set. As this eliminates the branch,
    // such optimization should have happened prior to instruction selection.
    if (bit < 32) {
      EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
      EXPECT_EQ(kNotEqual, s[0]->flags_condition());
      EXPECT_EQ(4U, s[0]->InputCount());
      EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
      EXPECT_EQ(bit, s.ToInt64(s[0]->InputAt(1)));
    } else {
      EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
      EXPECT_EQ(kNotEqual, s[0]->flags_condition());
      EXPECT_EQ(4U, s[0]->InputCount());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       TestAndBranch64EqualWhenCanCoverFalse) {
  TRACED_FORRANGE(int, bit, 0, 63) {
    uint64_t mask = uint64_t{1} << bit;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock(), *c = m.NewBlock();
    OpIndex n = m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(mask));
    m.Branch(m.Word64Equal(n, m.Int64Constant(0)), a, b);
    m.Bind(a);
    m.Branch(m.Word64Equal(n, m.Int64Constant(3)), b, c);
    m.Bind(c);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));

    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64And, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(kArm64TestAndBranch, s[1]->arch_opcode());
    EXPECT_EQ(kEqual, s[1]->flags_condition());
    EXPECT_EQ(kArm64Cmp, s[2]->arch_opcode());
    EXPECT_EQ(kEqual, s[2]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, TestAndBranch64AndWhenCanCoverFalse) {
  TRACED_FORRANGE(int, bit, 0, 63) {
    uint64_t mask = uint64_t{1} << bit;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.TruncateWord64ToWord32(
                 m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(mask))),
             a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));

    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    // Only bits 0-31 can be encoded as an immediate to tbz/tbnz instructions.
    // For higher bits the bit will never be set. As this eliminates the branch,
    // such optimization should have happened prior to instruction selection.
    if (bit < 32) {
      EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
      EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
      EXPECT_EQ(4U, s[0]->InputCount());
    } else {
      EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
      EXPECT_EQ(4U, s[0]->InputCount());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, TestAndBranch32AndWhenCanCoverFalse) {
  TRACED_FORRANGE(int, bit, 0, 31) {
    uint32_t mask = uint32_t{1} << bit;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(mask)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));

    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(4U, s[0]->InputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32EqualZeroAndBranchWithOneBitMask) {
  TRACED_FORRANGE(int, bit, 0, 31) {
    uint32_t mask = 1 << bit;
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(
        m.Word32Equal(m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(mask)),
                      m.Int32Constant(0)),
        a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(bit, s.ToInt32(s[0]->InputAt(1)));
  }

  TRACED_FORRANGE(int, bit, 0, 31) {
    uint32_t mask = 1 << bit;
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word32NotEqual(
                 m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(mask)),
                 m.Int32Constant(0)),
             a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(bit, s.ToInt32(s[0]->InputAt(1)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64EqualZeroAndBranchWithOneBitMask) {
  TRACED_FORRANGE(int, bit, 0, 63) {
    uint64_t mask = uint64_t{1} << bit;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(
        m.Word64Equal(m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(mask)),
                      m.Int64Constant(0)),
        a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(bit, s.ToInt64(s[0]->InputAt(1)));
  }

  TRACED_FORRANGE(int, bit, 0, 63) {
    uint64_t mask = uint64_t{1} << bit;
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Word64NotEqual(
                 m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(mask)),
                 m.Int64Constant(0)),
             a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(bit, s.ToInt64(s[0]->InputAt(1)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CompareAgainstZeroAndBranch) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    V<Word32> p0 = m.Parameter(0);
    m.Branch(p0, a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Word32BinaryNot(p0), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, EqualZeroAndBranch) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Word32Equal(p0, m.Int32Constant(0)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Word32NotEqual(p0, m.Int32Constant(0)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Word64Equal(p0, m.Int64Constant(0)), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Word64NotEqual(p0, m.Int64Constant(0)), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, BranchHints) {
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Word64NotEqual(p0, m.Int64Constant(0)), a, b, BranchHint::kTrue);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch, s[0]->arch_opcode());
    EXPECT_TRUE(s[0]->branch_hinted());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32(),
                    MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    OpIndex p1 = m.Parameter(1);
    m.Branch(m.Int32LessThan(p0, p1), a, b, BranchHint::kFalse);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_TRUE(s[0]->branch_hinted());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex p0 = m.Parameter(0);
    m.Branch(m.Uint64LessThanOrEqual(p0, m.Int64Constant(42)), a, b,
             BranchHint::kNone);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_FALSE(s[0]->branch_hinted());
  }
}

#if V8_ENABLE_WEBASSEMBLY
TEST_F(TurboshaftInstructionSelectorTest, ConditionalTraps) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32(), MachineType::Int32());
    OpIndex a = m.Int32LessThan(m.Parameter(0), m.Parameter(1));
    OpIndex b = m.Int32LessThan(m.Parameter(0), m.Parameter(2));
    m.TrapIf(m.Word32BitwiseAnd(a, b), TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_trap, s[0]->flags_mode());
    EXPECT_EQ(10U, s[0]->InputCount());
    EXPECT_EQ(0U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    OpIndex a = m.Word64Equal(m.Parameter(0), m.Parameter(1));
    OpIndex b = m.Word64Equal(m.Parameter(0), m.Parameter(2));
    OpIndex c = m.Word64NotEqual(m.Parameter(0), m.Int64Constant(42));
    m.TrapIf(m.Word32BitwiseOr(m.Word32BitwiseOr(a, b), c),
             TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_trap, s[0]->flags_mode());
    EXPECT_EQ(15U, s[0]->InputCount());
    EXPECT_EQ(0U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    OpIndex a = m.Word64Equal(m.Parameter(0), m.Int64Constant(30));
    OpIndex b = m.Word64Equal(m.Parameter(0), m.Int64Constant(50));
    OpIndex c = m.Uint64LessThanOrEqual(m.Parameter(0), m.Parameter(1));
    OpIndex d = m.Int64LessThan(m.Parameter(0), m.Parameter(2));
    m.TrapIf(
        m.Word32BitwiseAnd(m.Word32BitwiseAnd(m.Word32BitwiseOr(a, b), c), d),
        TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(50, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_conditional_trap, s[0]->flags_mode());
    EXPECT_EQ(20U, s[0]->InputCount());
    EXPECT_EQ(0U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    OpIndex src = m.Parameter(0);
    OpIndex dst = m.Parameter(1);
    OpIndex size = m.Parameter(2);
    constexpr int kMaxSize = 16;
    constexpr int kLimit = 4096;

    m.TrapIfNot(m.Word32BitwiseAnd(
                    m.Word32BitwiseAnd(m.UintPtrLessThanOrEqual(src, kLimit),
                                       m.UintPtrLessThanOrEqual(dst, kLimit)),
                    m.UintPtrLessThanOrEqual(size, kMaxSize)),
                TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_trap, s[0]->flags_mode());
    EXPECT_EQ(15U, s[0]->InputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    OpIndex mem_size = m.Parameter(0);
    OpIndex offset_limit = m.Parameter(1);
    OpIndex offset = m.Parameter(2);
    constexpr int kSize = 100;
    m.TrapIfNot(
        m.Word32BitwiseAnd(m.UintPtrLessThanOrEqual(offset, offset_limit),
                           m.UintPtrLessThanOrEqual(kSize, mem_size)),
        TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_trap, s[0]->flags_mode());
    EXPECT_EQ(10U, s[0]->InputCount());
  }
  {
    // kMaxCompareChainSize limit
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    OpIndex a = m.Word64Equal(m.Parameter(0), m.Int64Constant(30));
    OpIndex b = m.Word64Equal(m.Parameter(0), m.Int64Constant(50));
    OpIndex c = m.Uint64LessThanOrEqual(m.Parameter(0), m.Parameter(1));
    OpIndex d = m.Int64LessThan(m.Parameter(0), m.Parameter(2));
    OpIndex e = m.Int64LessThan(m.Parameter(1), m.Parameter(2));
    m.TrapIf(m.Word32BitwiseOr(
                 m.Word32BitwiseAnd(
                     m.Word32BitwiseAnd(m.Word32BitwiseOr(a, b), c), d),
                 e),
             TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_trap, s[0]->flags_mode());
    EXPECT_EQ(25U, s[0]->InputCount());
  }
  {
    // Exceeds kMaxCompareChainSize limit
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    OpIndex a = m.Word64Equal(m.Parameter(0), m.Int64Constant(30));
    OpIndex b = m.Word64Equal(m.Parameter(0), m.Int64Constant(50));
    OpIndex c = m.Uint64LessThanOrEqual(m.Parameter(0), m.Parameter(1));
    OpIndex d = m.Int64LessThan(m.Parameter(0), m.Parameter(2));
    OpIndex e = m.Int64LessThan(m.Parameter(1), m.Parameter(2));
    OpIndex f = m.Word64Equal(m.Parameter(1), m.Parameter(2));
    m.TrapIf(m.Word32BitwiseOr(
                 m.Word32BitwiseOr(
                     m.Word32BitwiseAnd(
                         m.Word32BitwiseAnd(m.Word32BitwiseOr(a, b), c), d),
                     e),
                 f),
             TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_NE(kFlags_conditional_trap, s[0]->flags_mode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CompareAgainstZeroAndTrap) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex p0 = m.Parameter(0);
    m.TrapIf(m.Word32Equal(p0, m.Int32Constant(0)), TrapId::kTrapDivByZero);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());  // The trap id is also an input.
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex p0 = m.Parameter(0);
    m.TrapIfNot(p0, TrapId::kTrapIllegalCast);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64());
    OpIndex p0 = m.Parameter(0);
    m.TrapIf(m.Word64Equal(p0, m.Int64Constant(0)), TrapId::kTrapDivByZero);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64CompareAndBranch, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, TestAndBranchTrap) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex p0 = m.Parameter(0);
    m.TrapIf(m.Word32BitwiseAnd(p0, m.Int32Constant(1 << 5)),
             TrapId::kTrapIllegalCast);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(5, s.ToInt32(s[0]->InputAt(1)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex p0 = m.Parameter(0);
    m.TrapIfNot(m.Word32BitwiseAnd(p0, m.Int32Constant(1)),
                TrapId::kTrapIllegalCast);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(1)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64());
    OpIndex p0 = m.Parameter(0);
    m.TrapIf(m.Word64Equal(
                 m.Word64BitwiseAnd(p0, m.Int64Constant(uint64_t{1} << 40)),
                 m.Int64Constant(0)),
             TrapId::kTrapIllegalCast);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(40, s.ToInt32(s[0]->InputAt(1)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex p0 = m.Parameter(0);
    m.TrapIf(m.Word32Equal(m.Word32BitwiseAnd(p0, m.Int32Constant(1 << 3)),
                           m.Int32Constant(1 << 3)),
             TrapId::kTrapIllegalCast);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(3, s.ToInt32(s[0]->InputAt(1)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex p0 = m.Parameter(0);
    m.TrapIf(m.Int32LessThan(p0, m.Int32Constant(0)),
             TrapId::kTrapMemOutOfBounds);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_trap, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(31, s.ToInt32(s[0]->InputAt(1)));
  }
}
#endif  // V8_ENABLE_WEBASSEMBLY

TEST_F(TurboshaftInstructionSelectorTest, ConditionalBranches) {
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cond_a = m.Int64LessThan(m.Parameter(0), m.Parameter(1));
    OpIndex cond_b = m.Int64LessThan(m.Parameter(0), m.Parameter(2));
    m.Branch(m.Word32BitwiseAnd(cond_a, cond_b), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_branch, s[0]->flags_mode());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32(),
                    MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cond_a = m.Int32LessThan(m.Parameter(0), m.Parameter(1));
    OpIndex cond_b = m.Int32LessThan(m.Parameter(0), m.Parameter(2));
    m.Branch(m.Word32BitwiseOr(cond_a, cond_b), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_branch, s[0]->flags_mode());
  }
  {
    // Test that we accept tagged inputs.
    StreamBuilder m(this, MachineType::Int64(), MachineType::AnyTagged(),
                    MachineType::AnyTagged(), MachineType::AnyTagged());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cond_a = m.TaggedEqual(m.Parameter(0), m.Parameter(1));
    OpIndex cond_b = m.TaggedEqual(m.Parameter(0), m.Parameter(2));
    m.Branch(m.Word32BitwiseOr(cond_a, cond_b), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    if (COMPRESS_POINTERS_BOOL) {
      EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    } else {
      EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    }
    EXPECT_EQ(kFlags_conditional_branch, s[0]->flags_mode());
  }
  {
    // Test that the 32-bit compare becomes the first cmp in the chain,
    // because of its immediate.
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cond_a = m.Int64LessThan(m.Parameter(0), m.Parameter(1));
    OpIndex cond_b = m.Word32Equal(m.Parameter(2), m.Int32Constant(0x2d));
    m.Branch(m.Word32BitwiseAnd(cond_a, cond_b), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(0x2d, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_conditional_branch, s[0]->flags_mode());
  }
  {
    // Test float32 support
    StreamBuilder m(this, MachineType::Int64(), MachineType::Float32(),
                    MachineType::Float32(), MachineType::Float32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cond_a = m.Float32Equal(m.Float32Constant(0.0), m.Parameter(0));
    OpIndex cond_b = m.Float32LessThan(m.Parameter(1), m.Parameter(2));
    m.Branch(m.Word32BitwiseOr(cond_a, cond_b), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Float32Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_branch, s[0]->flags_mode());
  }
  {
    // Test float64 support
    StreamBuilder m(this, MachineType::Int64(), MachineType::Float64(),
                    MachineType::Float64(), MachineType::Float64());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cond_a = m.Float64Equal(m.Parameter(1), m.Parameter(0));
    OpIndex not_cond_a = m.Word32Equal(cond_a, m.Int32Constant(0));
    OpIndex cond_b =
        m.Float64LessThanOrEqual(m.Parameter(2), m.Float64Constant(9.9));
    m.Branch(m.Word32BitwiseAnd(not_cond_a, cond_b), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(kArm64Float64Cmp, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_conditional_branch, s[0]->flags_mode());
  }
}

// -----------------------------------------------------------------------------
// CCMP branch-cascade fusion.

namespace {
// Returns the fused cascade instruction, or nullptr if the cascade was not
// fused. The fused instruction is the one with a conditional-branch flags-mode.
const Instruction* FindFusedCcmpBranch(
    const TurboshaftInstructionSelectorTest::Stream& s) {
  const Instruction* found = nullptr;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i]->flags_mode() == kFlags_conditional_branch) {
      EXPECT_EQ(nullptr, found);
      found = s[i];
    }
  }
  return found;
}
}  // namespace

TEST_F(TurboshaftInstructionSelectorTest, CcmpBranchCascadeEligible) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(2)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    const Instruction* ccmp = FindFusedCcmpBranch(s);
    ASSERT_NE(nullptr, ccmp);
    EXPECT_EQ(kArm64Cmp32, ccmp->arch_opcode());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex x = m.Parameter(0);
    OpIndex shared = m.Parameter(1);
    Block *t1 = m.NewBlock(), *t2 = m.NewBlock(), *b = m.NewBlock();
    Block *merge = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(3)), t1, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(4)), t2, f);
    m.Bind(t1);
    m.Goto(merge);
    m.Bind(t2);
    m.Goto(merge);
    m.Bind(merge);
    OpIndex phi = m.Phi(MachineRepresentation::kWord32, shared, shared);
    m.Return(phi);
    m.Bind(f);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_NE(nullptr, FindFusedCcmpBranch(s));
  }
  {
    // Immediate-range asymmetry. The head compare is a regular cmp with a
    // 12-bit immediate range. The fused compare is a ccmp with a 5-bit
    // immediate range.
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(100)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(5)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_NE(nullptr, FindFusedCcmpBranch(s));
  }
  {
    // Negated immediates in -31..-1 fold into ccmp (MacroAssembler emits ccmn).
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(-1)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(-31)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_NE(nullptr, FindFusedCcmpBranch(s));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CcmpBranchCascadeIneligible) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex x = m.Parameter(0);
    OpIndex y = m.Parameter(1);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(y, m.Int32Constant(2)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "different variables";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t, b);
    m.Bind(b);
    m.Branch(m.Int32LessThan(x, m.Int32Constant(2)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "non-equality compare";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word64Equal(x, m.Int64Constant(1)), t, b);
    m.Bind(b);
    m.Branch(m.Word64Equal(x, m.Int64Constant(2)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "word64 representation";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    V<Word32> cond_a = m.Word32Equal(x, m.Int32Constant(1));
    m.Branch(cond_a, t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(2)), t, f);
    m.Bind(t);
    m.Return(cond_a);
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "head compare has extra use";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(100)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s))
        << "fused constant outside ccmp immediate range";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(-1)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(-32)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s))
        << "negative fused constant outside ccmp immediate range";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *t1 = m.NewBlock(), *t2 = m.NewBlock(), *b = m.NewBlock();
    Block* f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t1, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(2)), t2, f);
    m.Bind(t1);
    m.Return(m.Int32Constant(11));
    m.Bind(t2);
    m.Return(m.Int32Constant(33));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "true edges do not merge";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    OpIndex v1 = m.Parameter(1);
    OpIndex v2 = m.Parameter(2);
    Block *t1 = m.NewBlock(), *t2 = m.NewBlock(), *b = m.NewBlock();
    Block *merge = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t1, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(2)), t2, f);
    m.Bind(t1);
    m.Goto(merge);
    m.Bind(t2);
    m.Goto(merge);
    m.Bind(merge);
    OpIndex phi = m.Phi(MachineRepresentation::kWord32, v1, v2);
    m.Return(phi);
    m.Bind(f);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "merge phi inputs differ";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex x = m.Parameter(0);
    Block *head = m.NewBlock(), *t = m.NewBlock(), *b = m.NewBlock();
    Block* f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(5)), head, b);
    m.Bind(head);
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t, b);
    m.Bind(b);
    m.Branch(m.Word32Equal(x, m.Int32Constant(2)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s))
        << "fused block has multiple predecessors";
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Pointer());
    OpIndex x = m.Parameter(0);
    OpIndex mem = m.Parameter(1);
    Block *t = m.NewBlock(), *b = m.NewBlock(), *f = m.NewBlock();
    m.Branch(m.Word32Equal(x, m.Int32Constant(1)), t, b);
    m.Bind(b);
    m.Store(MachineRepresentation::kWord32, mem, m.IntPtrConstant(0), x,
            WriteBarrierKind::kNoWriteBarrier);
    m.Branch(m.Word32Equal(x, m.Int32Constant(2)), t, f);
    m.Bind(t);
    m.Return(m.Int32Constant(11));
    m.Bind(f);
    m.Return(m.Int32Constant(22));
    Stream s = m.Build();
    EXPECT_EQ(nullptr, FindFusedCcmpBranch(s)) << "side effect in fused block";
  }
}

// -----------------------------------------------------------------------------
// Add and subtract instructions with overflow.

using TurboshaftInstructionSelectorOvfAddSubTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, OvfParameter) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(m.Projection(m.Emit(dpi.op, m.Parameter(0), m.Parameter(1)), 1));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_LE(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_set, s[0]->flags_mode());
  EXPECT_EQ(kOverflow, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, OvfImmediateOnRight) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, type, type);
    OpIndex cst = dpi.machine_type == MachineType::Int32()
                      ? OpIndex{m.Int32Constant(imm)}
                      : OpIndex{m.Int64Constant(imm)};
    m.Return(m.Projection(m.Emit(dpi.op, m.Parameter(0), cst), 1));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_LE(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, ValParameter) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(m.Projection(m.Emit(dpi.op, m.Parameter(0), m.Parameter(1)), 0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_LE(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_none, s[0]->flags_mode());
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, ValImmediateOnRight) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, type, type);
    OpIndex cst = dpi.machine_type == MachineType::Int32()
                      ? OpIndex{m.Int32Constant(imm)}
                      : OpIndex{m.Int64Constant(imm)};
    m.Return(m.Projection(m.Emit(dpi.op, m.Parameter(0), cst), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_LE(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_none, s[0]->flags_mode());
  }
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, BothParameter) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  OpIndex n = m.Emit(dpi.op, m.Parameter(0), m.Parameter(1));
  OpIndex proj0 = type == MachineType::Int64()
                      ? m.TruncateWord64ToWord32(m.Projection(n, 0))
                      : m.Projection(n, 0);
  m.Return(m.Word32Equal(proj0, m.Projection(n, 1)));
  Stream s = m.Build();
  ASSERT_LE(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(2U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_set, s[0]->flags_mode());
  EXPECT_EQ(kOverflow, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, BothImmediateOnRight) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, type, type);
    OpIndex cst = dpi.machine_type == MachineType::Int32()
                      ? OpIndex{m.Int32Constant(imm)}
                      : OpIndex{m.Int64Constant(imm)};
    OpIndex n = m.Emit(dpi.op, m.Parameter(0), cst);
    OpIndex proj0 = type == MachineType::Int64()
                        ? m.TruncateWord64ToWord32(m.Projection(n, 0))
                        : m.Projection(n, 0);
    m.Return(m.Word32Equal(proj0, m.Projection(n, 1)));
    Stream s = m.Build();
    ASSERT_LE(1U, s.size());
    EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(2U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, BranchWithParameters) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  Block *a = m.NewBlock(), *b = m.NewBlock();
  OpIndex n = m.Emit(dpi.op, m.Parameter(0), m.Parameter(1));
  m.Branch(V<Word32>::Cast(m.Projection(n, 1)), a, b);
  m.Bind(a);
  m.Return(m.Int32Constant(0));
  m.Bind(b);
  m.Return(m.Projection(n, 0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
  EXPECT_EQ(kOverflow, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, BranchWithImmediateOnRight) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, type, type);
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex cst = dpi.machine_type == MachineType::Int32()
                      ? OpIndex{m.Int32Constant(imm)}
                      : OpIndex{m.Int64Constant(imm)};
    OpIndex n = m.Emit(dpi.op, m.Parameter(0), cst);
    m.Branch(V<Word32>::Cast(m.Projection(n, 1)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(0));
    m.Bind(b);
    m.Return(m.Projection(n, 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorOvfAddSubTest, RORShift) {
  // ADD and SUB do not support ROR shifts, make sure we do not try
  // to merge them into the ADD/SUB instruction.
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  auto rotate = TSBinop::kWord64RotateRight;
  ArchOpcode rotate_opcode = kArm64Ror;
  if (type == MachineType::Int32()) {
    rotate = TSBinop::kWord32RotateRight;
    rotate_opcode = kArm64Ror32;
  }
  TRACED_FORRANGE(int32_t, imm, -32, 63) {
    StreamBuilder m(this, type, type, type);
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Emit(rotate, p1, m.Int32Constant(imm));
    m.Return(m.Projection(m.Emit(dpi.op, p0, r), 0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(rotate_opcode, s[0]->arch_opcode());
    EXPECT_EQ(dpi.arch_opcode, s[1]->arch_opcode());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorOvfAddSubTest,
                         ::testing::ValuesIn(kOvfAddSubInstructions));

TEST_F(TurboshaftInstructionSelectorTest, OvfFlagAddImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Projection(
        m.Int32AddCheckOverflow(m.Parameter(0), m.Int32Constant(imm)), 1));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_LE(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, OvfValAddImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Projection(
        m.Int32AddCheckOverflow(m.Parameter(0), m.Int32Constant(imm)), 0));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_LE(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_none, s[0]->flags_mode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, OvfBothAddImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex n = m.Int32AddCheckOverflow(m.Parameter(0), m.Int32Constant(imm));
    m.Return(m.Word32Equal(m.Projection(n, 0), m.Projection(n, 1)));
    Stream s = m.Build();

    ASSERT_LE(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(2U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, OvfBranchWithImmediateOnRight) {
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex n = m.Int32AddCheckOverflow(m.Parameter(0), m.Int32Constant(imm));
    m.Branch(V<Word32>::Cast(m.Projection(n, 1)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(0));
    m.Bind(b);
    m.Return(m.Projection(n, 0));
    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    ASSERT_EQ(4U, s[0]->InputCount());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, OvfValMulImmediateOnRight) {
  TRACED_FORRANGE(int32_t, shift, 0, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Projection(
        m.Int32MulCheckOverflow(m.Parameter(0), m.Int32Constant(1 << shift)),
        0));
    Stream s = m.Build();

    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Sbfiz, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Cmp, s[1]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_LE(1U, s[0]->OutputCount());
    EXPECT_EQ(32, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(kFlags_none, s[0]->flags_mode());
  }
}

// -----------------------------------------------------------------------------
// Branch-if-overflow fusion
struct OverflowBinopOp {
  TSBinop op;
  const char* constructor_name;
  ArchOpcode arch_opcode;
  bool is_64_bits;
};

std::ostream& operator<<(std::ostream& os, const OverflowBinopOp& bop) {
  return os << bop.constructor_name;
}

// Note that multiplication isn't tested because multiplication doesn't set
// flags on Arm64, and thus BranchIfOverflow fusion cannot happen.
const OverflowBinopOp kOverflowBinaryOperationsForBranchFusion[] = {
    {TSBinop::kInt32AddCheckOverflow, "Int32AddCheckOverflow", kArm64Add32,
     false},
    {TSBinop::kInt64AddCheckOverflow, "Int64AddCheckOverflow", kArm64Add, true},
    {TSBinop::kInt32SubCheckOverflow, "kInt32SubCheckOverflow", kArm64Sub32,
     false},
    {TSBinop::kInt64SubCheckOverflow, "kInt64SubCheckOverflow", kArm64Sub,
     true}};

using TurboshaftInstructionSelectorBranchIfOverflowTest =
    TurboshaftInstructionSelectorTestWithParam<OverflowBinopOp>;

TEST_P(TurboshaftInstructionSelectorBranchIfOverflowTest,
       BranchIfZeroWithParameters) {
  const OverflowBinopOp ovf_binop = GetParam();
  MachineType in_out_type =
      ovf_binop.is_64_bits ? MachineType::Int64() : MachineType::Int32();
  StreamBuilder m(this, in_out_type, in_out_type, in_out_type);
  Block *a = m.NewBlock(), *b = m.NewBlock();
  OpIndex n = m.Emit(ovf_binop.op, m.Parameter(0), m.Parameter(1));
  m.Branch(m.Word32Equal(m.Projection(n, 1), m.Int32Constant(0)), a, b);
  m.Bind(a);
  m.Return(m.Projection(n, 0));
  m.Bind(b);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(ovf_binop.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
  EXPECT_EQ(kNotOverflow, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorBranchIfOverflowTest,
       BranchIfNotZeroWithParameters) {
  const OverflowBinopOp ovf_binop = GetParam();
  MachineType in_out_type =
      ovf_binop.is_64_bits ? MachineType::Int64() : MachineType::Int32();
  StreamBuilder m(this, in_out_type, in_out_type, in_out_type);
  Block *a = m.NewBlock(), *b = m.NewBlock();
  OpIndex n = m.Emit(ovf_binop.op, m.Parameter(0), m.Parameter(1));
  m.Branch(m.Word32NotEqual(m.Projection(n, 1), m.Int32Constant(0)), a, b);
  m.Bind(a);
  m.Return(m.Projection(n, 0));
  m.Bind(b);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(ovf_binop.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
  EXPECT_EQ(kOverflow, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorBranchIfOverflowTest,
       BranchIfOverflowWithLoop) {
  const OverflowBinopOp ovf_binop = GetParam();
  MachineType in_out_type =
      ovf_binop.is_64_bits ? MachineType::Int64() : MachineType::Int32();
  StreamBuilder m(this, in_out_type, in_out_type, in_out_type);

  WordRepresentation phi_repr = ovf_binop.is_64_bits
                                    ? WordRepresentation::Word64()
                                    : WordRepresentation::Word32();

  Block* loop_header = m.NewLoopHeader();
  Block *b1 = m.NewBlock(), *b2 = m.NewBlock();

  OpIndex v1 = m.Parameter(0);
  OpIndex v2 = m.Parameter(0);

  m.Goto(loop_header);
  m.Bind(loop_header);
  OpIndex phi = m.PendingLoopPhi(v1, phi_repr);
  OpIndex binop = m.Emit(ovf_binop.op, v1, v2);
  m.Branch(m.Word32Equal(m.Projection(binop, 1), 0), b1, b2);
  m.Bind(b2);
  m.Goto(loop_header);
  m.Bind(b1);
  m.Return(v1);

  m.output_graph().Replace<PhiOp>(
      phi, base::VectorOf<OpIndex>({v1, m.Projection(binop, 0)}), phi_repr);

  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(ovf_binop.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_branch, s[0]->flags_mode());
  EXPECT_EQ(kNotOverflow, s[0]->flags_condition());
}

INSTANTIATE_TEST_SUITE_P(
    TurboshaftInstructionSelectorTest,
    TurboshaftInstructionSelectorBranchIfOverflowTest,
    ::testing::ValuesIn(kOverflowBinaryOperationsForBranchFusion));

// -----------------------------------------------------------------------------
// Switches.

namespace {
template <typename StreamBuilder>
void GenerateTestSwitch(OpIndex param, StreamBuilder& m, int n,
                        SwitchOp::Case* cases) {
  Block *default_case = m.NewBlock(), *end = m.NewBlock();
  m.Switch(param, base::VectorOf(cases, n), default_case);
  for (int i = 0; i < n; i++) {
    auto c = cases[i];
    m.Bind(c.destination);
    m.Goto(end);
  }
  m.Bind(default_case);
  m.Goto(end);

  m.Bind(end);
  m.Return(param);
}
}  // namespace

TEST_F(TurboshaftInstructionSelectorTest, BinarySwitch) {
  StreamBuilder m(this, MachineType::TaggedSigned(),
                  MachineType::TaggedSigned());
  OpIndex param = m.Parameter(0);
  // We need more than 4 cases to generate a table switch.
  SwitchOp::Case cases[] = {
      {0, m.NewBlock(), BranchHint::kNone},
      {1, m.NewBlock(), BranchHint::kNone},
      {2, m.NewBlock(), BranchHint::kNone},
  };
  GenerateTestSwitch<StreamBuilder>(param, m, 3, cases);

  Stream s = m.Build(kAllExceptNopInstructions);
  EXPECT_EQ(kArchBinarySearchSwitch, s[0]->arch_opcode());
  EXPECT_FALSE(s.BlockAt(1)->IsTableSwitchTarget());
  EXPECT_FALSE(s.BlockAt(2)->IsTableSwitchTarget());
  EXPECT_FALSE(s.BlockAt(3)->IsTableSwitchTarget());
  EXPECT_FALSE(s.BlockAt(4)->IsTableSwitchTarget());
}

TEST_F(TurboshaftInstructionSelectorTest, TableSwitch) {
  StreamBuilder m(this, MachineType::TaggedSigned(),
                  MachineType::TaggedSigned());
  OpIndex param = m.Parameter(0);
  // We need more than 4 cases to generate a table switch.
  SwitchOp::Case cases[] = {
      {0, m.NewBlock(), BranchHint::kNone},
      {1, m.NewBlock(), BranchHint::kNone},
      {2, m.NewBlock(), BranchHint::kNone},
      {3, m.NewBlock(), BranchHint::kNone},
      {4, m.NewBlock(), BranchHint::kNone},
  };
  GenerateTestSwitch<StreamBuilder>(param, m, 5, cases);

  Stream s = m.Build(kAllExceptNopInstructions);

  EXPECT_EQ(kArm64Mov32, s[0]->arch_opcode());

  EXPECT_EQ(kArchTableSwitch, s[1]->arch_opcode());
  // With no gaps in the switch, the default block is not reached via an
  // indirect jump.
  EXPECT_FALSE(s.BlockAt(1)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(2)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(3)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(4)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(5)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(6)->IsTableSwitchTarget());
}

TEST_F(TurboshaftInstructionSelectorTest, TableSwitchWithGaps) {
  StreamBuilder m(this, MachineType::TaggedSigned(),
                  MachineType::TaggedSigned());
  OpIndex param = m.Parameter(0);
  // We need more than 4 cases to generate a table switch.
  SwitchOp::Case cases[] = {
      {0, m.NewBlock(), BranchHint::kNone},
      {1, m.NewBlock(), BranchHint::kNone},
      // 2: Gap
      {3, m.NewBlock(), BranchHint::kNone},
      {4, m.NewBlock(), BranchHint::kNone},
      // 5: Gap
      {6, m.NewBlock(), BranchHint::kNone},
  };
  GenerateTestSwitch<StreamBuilder>(param, m, 5, cases);

  Stream s = m.Build(kAllExceptNopInstructions);

  EXPECT_EQ(kArm64Mov32, s[0]->arch_opcode());

  EXPECT_EQ(kArchTableSwitch, s[1]->arch_opcode());
  // The gaps mean that the default block may be reached via an indirect jump.
  EXPECT_TRUE(s.BlockAt(1)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(2)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(3)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(4)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(5)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(6)->IsTableSwitchTarget());
}

TEST_F(TurboshaftInstructionSelectorTest, TableSwitchImplicitZeroExtend) {
  StreamBuilder m(this, MachineType::TaggedSigned(),
                  MachineType::TaggedSigned());
  OpIndex param = m.Parameter(0);
  // We need more than 4 cases to generate a table switch.
  SwitchOp::Case cases[] = {
      {0, m.NewBlock(), BranchHint::kNone},
      {1, m.NewBlock(), BranchHint::kNone},
      {2, m.NewBlock(), BranchHint::kNone},
      {3, m.NewBlock(), BranchHint::kNone},
      {4, m.NewBlock(), BranchHint::kNone},
  };
  GenerateTestSwitch<StreamBuilder>(
      m.Word32BitwiseAnd(param, m.Int32Constant(0xff)), m, 5, cases);

  Stream s = m.Build(kAllExceptNopInstructions);

  EXPECT_EQ(kArm64And32, s[0]->arch_opcode());

  EXPECT_EQ(kArchTableSwitch, s[1]->arch_opcode());
  // With no gaps in the switch, the default block is not reached via an
  // indirect jump.
  EXPECT_FALSE(s.BlockAt(1)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(2)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(3)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(4)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(5)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(6)->IsTableSwitchTarget());
}

TEST_F(TurboshaftInstructionSelectorTest, TableSwitchNonZeroMinimum) {
  StreamBuilder m(this, MachineType::TaggedSigned(),
                  MachineType::TaggedSigned());
  OpIndex param = m.Parameter(0);
  // We need more than 4 cases to generate a table switch.
  SwitchOp::Case cases[] = {
      {42, m.NewBlock(), BranchHint::kNone},
      {43, m.NewBlock(), BranchHint::kNone},
      {44, m.NewBlock(), BranchHint::kNone},
      {45, m.NewBlock(), BranchHint::kNone},
      {46, m.NewBlock(), BranchHint::kNone},
  };
  GenerateTestSwitch<StreamBuilder>(param, m, 5, cases);

  Stream s = m.Build(kAllExceptNopInstructions);

  EXPECT_EQ(kArm64Sub32, s[0]->arch_opcode());
  EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
  EXPECT_EQ(42, s.ToInt32(s[0]->InputAt(1)));

  EXPECT_EQ(kArchTableSwitch, s[1]->arch_opcode());
  // With no gaps in the switch, the default block is not reached via an
  // indirect jump.
  EXPECT_FALSE(s.BlockAt(1)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(2)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(3)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(4)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(5)->IsTableSwitchTarget());
  EXPECT_TRUE(s.BlockAt(6)->IsTableSwitchTarget());
}

// -----------------------------------------------------------------------------
// Shift instructions.

using TurboshaftInstructionSelectorShiftTest =
    TurboshaftInstructionSelectorTestWithParam<Shift>;

TEST_P(TurboshaftInstructionSelectorShiftTest, Parameter) {
  const Shift shift = GetParam();
  const MachineType type = shift.mi.machine_type;
  StreamBuilder m(this, type, type, MachineType::Int32());
  m.Return(m.Emit(shift.mi.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(shift.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorShiftTest, Immediate) {
  const Shift shift = GetParam();
  const MachineType type = shift.mi.machine_type;
  TRACED_FORRANGE(int32_t, imm, 0,
                  ((1 << ElementSizeLog2Of(type.representation())) * 8) - 1) {
    StreamBuilder m(this, type, type);
    m.Return(m.Emit(shift.mi.op, m.Parameter(0), m.Int32Constant(imm)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(shift.mi.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorShiftTest,
                         ::testing::ValuesIn(kShiftInstructions));

TEST_F(TurboshaftInstructionSelectorTest, Word64ShlWithChangeInt32ToInt64) {
  TRACED_FORRANGE(int32_t, x, 32, 63) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const n =
        m.Word64ShiftLeft(m.ChangeInt32ToInt64(p0), m.Int32Constant(x));
    m.Return(n);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Lsl, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(x, s.ToInt64(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64ShlWithChangeUint32ToUint64) {
  TRACED_FORRANGE(int32_t, x, 32, 63) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Uint32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const n =
        m.Word64ShiftLeft(m.ChangeUint32ToUint64(p0), m.Int32Constant(x));
    m.Return(n);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Lsl, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(x, s.ToInt64(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64ShlBelow32WithChangeInt32ToInt64) {
  TRACED_FORRANGE(int32_t, x, 1, 31) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const n =
        m.Word64ShiftLeft(m.ChangeInt32ToInt64(p0), m.Int32Constant(x));
    m.Return(n);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sbfiz, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(x, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(32, s.ToInt32(s[0]->InputAt(2)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64ShlBelow32WithChangeUint32ToUint64) {
  TRACED_FORRANGE(int32_t, x, 1, 31) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Uint32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const n =
        m.Word64ShiftLeft(m.ChangeUint32ToUint64(p0), m.Int32Constant(x));
    m.Return(n);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ubfiz, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(x, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(32, s.ToInt32(s[0]->InputAt(2)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, TruncateWord64ToWord32WithWord64Sar) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int64());
  OpIndex const p = m.Parameter(0);
  OpIndex const t = m.TruncateWord64ToWord32(
      m.Word64ShiftRightArithmetic(p, m.Int32Constant(32)));
  m.Return(t);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Asr, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(32, s.ToInt64(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest,
       TruncateWord64ToWord32WithWord64ShiftRightLogical) {
  TRACED_FORRANGE(int32_t, x, 32, 63) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64());
    OpIndex const p = m.Parameter(0);
    OpIndex const t = m.TruncateWord64ToWord32(
        m.Word64ShiftRightLogical(p, m.Int32Constant(x)));
    m.Return(t);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Lsr, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(x, s.ToInt64(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

// -----------------------------------------------------------------------------
// Mul and Div instructions.

using TurboshaftInstructionSelectorMulDivTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorMulDivTest, Parameter) {
  const MachInst2 dpi = GetParam();
  const MachineType type = dpi.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(m.Emit(dpi.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(dpi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorMulDivTest,
                         ::testing::ValuesIn(kMulDivInstructions));

namespace {

struct MulDPInst {
  const char* mul_constructor_name;
  TSBinop mul_op;
  TSBinop add_op;
  TSBinop sub_op;
  ArchOpcode multiply_add_arch_opcode;
  ArchOpcode multiply_sub_arch_opcode;
  ArchOpcode multiply_neg_arch_opcode;
  MachineType machine_type;
};

std::ostream& operator<<(std::ostream& os, const MulDPInst& inst) {
  return os << inst.mul_constructor_name;
}

}  // namespace

static const MulDPInst kMulDPInstructions[] = {
    {"Word32Mul", TSBinop::kWord32Mul, TSBinop::kWord32Add, TSBinop::kWord32Sub,
     kArm64Madd32, kArm64Msub32, kArm64Mneg32, MachineType::Int32()},
    {"Word64Mul", TSBinop::kWord64Mul, TSBinop::kWord64Add, TSBinop::kWord64Sub,
     kArm64Madd, kArm64Msub, kArm64Mneg, MachineType::Int64()}};

using TurboshaftInstructionSelectorIntDPWithIntMulTest =
    TurboshaftInstructionSelectorTestWithParam<MulDPInst>;

TEST_P(TurboshaftInstructionSelectorIntDPWithIntMulTest, AddWithMul) {
  const MulDPInst mdpi = GetParam();
  const MachineType type = mdpi.machine_type;
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_op, m.Parameter(1), m.Parameter(2));
    m.Return(m.Emit(mdpi.add_op, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_op, m.Parameter(0), m.Parameter(1));
    m.Return(m.Emit(mdpi.add_op, n, m.Parameter(2)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorIntDPWithIntMulTest, SubWithMul) {
  const MulDPInst mdpi = GetParam();
  const MachineType type = mdpi.machine_type;
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_op, m.Parameter(1), m.Parameter(2));
    m.Return(m.Emit(mdpi.sub_op, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_sub_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorIntDPWithIntMulTest, NegativeMul) {
  const MulDPInst mdpi = GetParam();
  const MachineType type = mdpi.machine_type;
  {
    StreamBuilder m(this, type, type, type);
    OpIndex n = m.Emit(mdpi.sub_op, BuildConstant(&m, type, 0), m.Parameter(0));
    m.Return(m.Emit(mdpi.mul_op, n, m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_neg_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex n = m.Emit(mdpi.sub_op, BuildConstant(&m, type, 0), m.Parameter(1));
    m.Return(m.Emit(mdpi.mul_op, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_neg_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorIntDPWithIntMulTest,
                         ::testing::ValuesIn(kMulDPInstructions));

#if V8_ENABLE_WEBASSEMBLY

namespace {

struct SIMDIntNarrowingInst {
  const char* name;
  TSBinop operation;
  ArchOpcode narrow_opcode;
  ArchOpcode narrow2_opcode;
  int lane_size;
};

std::ostream& operator<<(std::ostream& os, const SIMDIntNarrowingInst& inst) {
  return os << inst.name;
}

const SIMDIntNarrowingInst kSIMDIntNarrowingInstructions[] = {
    {"I16x8SConvertI32x4", TSBinop::kI16x8SConvertI32x4, kArm64Sqxtn,
     kArm64Sqxtn2, 32},
    {"I16x8UConvertI32x4", TSBinop::kI16x8UConvertI32x4, kArm64Sqxtun,
     kArm64Sqxtun2, 32},
    {"I8x16SConvertI16x8", TSBinop::kI8x16SConvertI16x8, kArm64Sqxtn,
     kArm64Sqxtn2, 16},
    {"I8x16UConvertI16x8", TSBinop::kI8x16UConvertI16x8, kArm64Sqxtun,
     kArm64Sqxtun2, 16},
};

}  // namespace

using TurboshaftInstructionSelectorSIMDIntNarrowingTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDIntNarrowingInst>;

TEST_P(TurboshaftInstructionSelectorSIMDIntNarrowingTest, Parameter) {
  const SIMDIntNarrowingInst param = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  const V<Simd128> low = m.Parameter(0);
  const V<Simd128> high = m.Parameter(1);
  const OpIndex result = m.Emit(param.operation, low, high);
  m.Return(result);
  const Stream s = m.Build();

  ASSERT_EQ(2U, s.size());

  EXPECT_EQ(param.narrow_opcode, s[0]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  ASSERT_EQ(1U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(low), s.ToVreg(s[0]->InputAt(0)));

  EXPECT_EQ(param.narrow2_opcode, s[1]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  ASSERT_EQ(2U, s[1]->InputCount());
  ASSERT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(high), s.ToVreg(s[1]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(result), s.ToVreg(s[1]->Output()));
  EXPECT_TRUE(s.IsSameAsInput(s[1]->Output(), 0));
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDIntNarrowingTest,
                         ::testing::ValuesIn(kSIMDIntNarrowingInstructions));

namespace {

struct SIMDIntTruncateInst {
  const char* name;
  TSBinop operation;
  int lane_size;
};

std::ostream& operator<<(std::ostream& os, const SIMDIntTruncateInst& inst) {
  return os << inst.name;
}

const SIMDIntTruncateInst kSIMDIntTruncateInstructions[] = {
    {"I8x16TruncateI16x8", TSBinop::kI8x16TruncateI16x8, 8},
    {"I16x8TruncateI32x4", TSBinop::kI16x8TruncateI32x4, 16},
};

}  // namespace

using TurboshaftInstructionSelectorSIMDIntTruncateTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDIntTruncateInst>;

TEST_P(TurboshaftInstructionSelectorSIMDIntTruncateTest, Truncate) {
  const SIMDIntTruncateInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder builder(this, type, type, type);
  const V<Simd128> low = builder.Parameter(0);
  const V<Simd128> high = builder.Parameter(1);
  const OpIndex result = builder.Emit(param.operation, low, high);
  builder.Return(result);
  const Stream stream = builder.Build();

  ASSERT_EQ(1U, stream.size());

  EXPECT_EQ(kArm64S128UnzipLeft, stream[0]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(stream[0]->opcode())));
  ASSERT_EQ(2U, stream[0]->InputCount());
  ASSERT_EQ(1U, stream[0]->OutputCount());
  EXPECT_EQ(stream.ToVreg(low), stream.ToVreg(stream[0]->InputAt(0)));
  EXPECT_EQ(stream.ToVreg(high), stream.ToVreg(stream[0]->InputAt(1)));
  EXPECT_EQ(stream.ToVreg(result), stream.ToVreg(stream[0]->Output()));
}

TEST_P(TurboshaftInstructionSelectorSIMDIntTruncateTest, ZeroUpperHalf) {
  const SIMDIntTruncateInst config = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder builder(this, type, type);
  const V<Simd128> low = builder.Parameter(0);
  const V<Simd128> zero = builder.Simd128Constant(Simd128ConstantOp::kZero);
  const OpIndex result = builder.Emit(config.operation, low, zero);
  builder.Return(result);
  const Stream stream = builder.Build();

  ASSERT_EQ(1U, stream.size());
  EXPECT_EQ(kArm64S128ExtractNarrow, stream[0]->arch_opcode());
  EXPECT_EQ(config.lane_size,
            LaneSizeBits(LaneSizeField::decode(stream[0]->opcode())));
  EXPECT_EQ(64,
            VectorLengthBits(VectorLengthField::decode(stream[0]->opcode())));
  ASSERT_EQ(1U, stream[0]->InputCount());
  ASSERT_EQ(1U, stream[0]->OutputCount());
  EXPECT_EQ(stream.ToVreg(low), stream.ToVreg(stream[0]->InputAt(0)));
  EXPECT_EQ(stream.ToVreg(result), stream.ToVreg(stream[0]->Output()));
}

TEST_P(TurboshaftInstructionSelectorSIMDIntTruncateTest, ZeroLowerHalf) {
  const SIMDIntTruncateInst config = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder builder(this, type, type);
  const V<Simd128> zero = builder.Simd128Constant(Simd128ConstantOp::kZero);
  const V<Simd128> high = builder.Parameter(0);
  builder.Return(builder.Emit(config.operation, zero, high));
  const Stream stream = builder.Build();

  ASSERT_EQ(2U, stream.size());
  EXPECT_EQ(kArm64S128Const, stream[0]->arch_opcode());
  EXPECT_EQ(kArm64S128UnzipLeft, stream[1]->arch_opcode());
  ASSERT_EQ(2U, stream[1]->InputCount());
  EXPECT_EQ(stream.ToVreg(stream[0]->Output()),
            stream.ToVreg(stream[1]->InputAt(0)));
  EXPECT_EQ(stream.ToVreg(high), stream.ToVreg(stream[1]->InputAt(1)));
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDIntTruncateTest,
                         ::testing::ValuesIn(kSIMDIntTruncateInstructions));

struct SIMDShiftInst {
  const char* shift_constructor_name;
  TSBinop shift_operation;
  ArchOpcode target_opcode;
  ArchOpcode shift_opcode;
  const int lane_size;
};

std::ostream& operator<<(std::ostream& os, const SIMDShiftInst& inst) {
  return os << inst.shift_constructor_name;
}

static const SIMDShiftInst kSIMDShiftTests[] = {
    {"I64x2Shl", TSBinop::kI64x2Shl, kArm64IShl, kArm64SShl, 64},
    {"I32x4Shl", TSBinop::kI32x4Shl, kArm64IShl, kArm64SShl, 32},
    {"I16x8Shl", TSBinop::kI16x8Shl, kArm64IShl, kArm64SShl, 16},
    {"I8x16Shl", TSBinop::kI8x16Shl, kArm64IShl, kArm64SShl, 8},

    {"I64x2ShrS", TSBinop::kI64x2ShrS, kArm64IShrS, kArm64SShl, 64},
    {"I32x4ShrS", TSBinop::kI32x4ShrS, kArm64IShrS, kArm64SShl, 32},
    {"I16x8ShrS", TSBinop::kI16x8ShrS, kArm64IShrS, kArm64SShl, 16},
    {"I8x16ShrS", TSBinop::kI8x16ShrS, kArm64IShrS, kArm64SShl, 8},

    {"I64x2ShrU", TSBinop::kI64x2ShrU, kArm64IShrU, kArm64UShl, 64},
    {"I32x4ShrU", TSBinop::kI32x4ShrU, kArm64IShrU, kArm64UShl, 32},
    {"I16x8ShrU", TSBinop::kI16x8ShrU, kArm64IShrU, kArm64UShl, 16},
    {"I8x16ShrU", TSBinop::kI8x16ShrU, kArm64IShrU, kArm64UShl, 8},
};

using TurboshaftInstructionSelectorSIMDShiftTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDShiftInst>;

TEST_P(TurboshaftInstructionSelectorSIMDShiftTest, NormalImmediate) {
  const SIMDShiftInst param = GetParam();
  for (int immediate : {2, param.lane_size + 2}) {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    V<Simd128> input = m.Parameter(0);
    m.Return(m.Emit(param.shift_operation, input, m.Int32Constant(immediate)));
    const Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(param.target_opcode, s[0]->arch_opcode());
    EXPECT_EQ(param.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[0]->InputAt(0)));
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(2, s.ToInt32(s[0]->InputAt(1)));
  }
}

TEST_P(TurboshaftInstructionSelectorSIMDShiftTest, ZeroShift) {
  const SIMDShiftInst param = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
  m.Return(m.Emit(param.shift_operation, m.Parameter(0), m.Int32Constant(0)));
  const Stream s = m.Build();

  ASSERT_EQ(0U, s.size());
}

TEST_P(TurboshaftInstructionSelectorSIMDShiftTest, LaneWidthShift) {
  const SIMDShiftInst param = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
  m.Return(m.Emit(param.shift_operation, m.Parameter(0),
                  m.Int32Constant(param.lane_size)));
  const Stream s = m.Build();

  ASSERT_EQ(0U, s.size());
}

TEST_P(TurboshaftInstructionSelectorSIMDShiftTest,
       VariableShiftMasksAndDuplicatesCount) {
  const SIMDShiftInst param = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Int32());
  V<Simd128> input = m.Parameter(0);
  V<Word32> count = m.Parameter(1);
  m.Return(m.Emit(param.shift_operation, input, count));
  const Stream s = m.Build();

  const bool is_left_shift = param.target_opcode == kArm64IShl;
  ASSERT_EQ(is_left_shift ? 3U : 4U, s.size());

  EXPECT_EQ(kArm64And32, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(count), s.ToVreg(s[0]->InputAt(0)));
  ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
  EXPECT_EQ(param.lane_size - 1, s.ToInt32(s[0]->InputAt(1)));

  EXPECT_EQ(kArm64ISplat, s[1]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  ASSERT_EQ(1U, s[1]->InputCount());
  ASSERT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));

  size_t shift_index = 2;
  if (!is_left_shift) {
    EXPECT_EQ(kArm64INeg, s[2]->arch_opcode());
    EXPECT_EQ(param.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
    ASSERT_EQ(1U, s[2]->InputCount());
    ASSERT_EQ(1U, s[2]->OutputCount());
    EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[2]->InputAt(0)));
    shift_index = 3;
  }

  EXPECT_EQ(param.shift_opcode, s[shift_index]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[shift_index]->opcode())));
  ASSERT_EQ(2U, s[shift_index]->InputCount());
  ASSERT_EQ(1U, s[shift_index]->OutputCount());
  EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[shift_index]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[shift_index - 1]->Output()),
            s.ToVreg(s[shift_index]->InputAt(1)));
}

class TurboshaftInstructionSelectorSIMDShrSTest
    : public TurboshaftInstructionSelectorTestWithParam<SIMDShiftInst> {};

TEST_P(TurboshaftInstructionSelectorSIMDShrSTest, ShrSByWidthMinusOne) {
  const SIMDShiftInst param = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> input = m.Parameter(0);
  m.Return(m.Emit(param.shift_operation, input,
                  m.Int32Constant(param.lane_size - 1)));
  const Stream s = m.Build();

  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64ILtS, s[0]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  ASSERT_EQ(1U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[0]->InputAt(0)));
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDShiftTest,
                         ::testing::ValuesIn(kSIMDShiftTests));

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDShrSTest,
                         ::testing::Values(kSIMDShiftTests[4],
                                           kSIMDShiftTests[5],
                                           kSIMDShiftTests[6],
                                           kSIMDShiftTests[7]));

TEST_F(TurboshaftInstructionSelectorTest, I32x4DotI8x16I7x16AddS) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> dot =
      m.I32x4DotI8x16I7x16AddS(m.Parameter(0), m.Parameter(1), m.Parameter(2));
  m.Return(dot);
  Stream s = m.Build();

  if (CpuFeatures::IsSupported(DOTPROD)) {
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64I32x4DotI8x16AddS, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(2)));
  } else {
    ASSERT_EQ(4U, s.size());
    EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));

    EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(1U, s[1]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[1]->InputAt(1)));

    EXPECT_EQ(kArm64IAddp, s[2]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
    EXPECT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(1U, s[1]->OutputCount());
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(1)), s.ToVreg(s[1]->Output()));

    EXPECT_EQ(kArm64Sadalp, s[3]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[3]->opcode())));
    EXPECT_EQ(2U, s[2]->InputCount());
    EXPECT_EQ(1U, s[2]->OutputCount());
    EXPECT_EQ(s.ToVreg(s[3]->InputAt(0)), s.ToVreg(m.Parameter(2)));
    EXPECT_EQ(s.ToVreg(s[3]->InputAt(1)), s.ToVreg(s[2]->Output()));
  }
}

using TurboshaftInstructionSelectorDotTest =
    TurboshaftInstructionSelectorTestWithParam<bool>;

TEST_P(TurboshaftInstructionSelectorDotTest, I32x4DotI8x16) {
  if (!CpuFeatures::IsSupported(DOTPROD)) return;

  const bool is_unsigned = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> dot = is_unsigned
                       ? m.I32x4DotI8x16U(m.Parameter(0), m.Parameter(1))
                       : m.I32x4DotI8x16S(m.Parameter(0), m.Parameter(1));
  m.Return(dot);
  Stream s = m.Build();

  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
  EXPECT_EQ(is_unsigned ? kArm64I32x4DotI8x16AddU : kArm64I32x4DotI8x16AddS,
            s[1]->arch_opcode());
  EXPECT_EQ(3U, s[1]->InputCount());
  EXPECT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[1]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(2)));
}

TEST_P(TurboshaftInstructionSelectorDotTest, I32x4AddWithDotI8x16OnLeft) {
  if (!CpuFeatures::IsSupported(DOTPROD)) return;

  const bool is_unsigned = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> dot = is_unsigned
                       ? m.I32x4DotI8x16U(m.Parameter(0), m.Parameter(1))
                       : m.I32x4DotI8x16S(m.Parameter(0), m.Parameter(1));
  m.Return(m.I32x4Add(dot, m.Parameter(2)));
  Stream s = m.Build();

  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(is_unsigned ? kArm64I32x4DotI8x16AddU : kArm64I32x4DotI8x16AddS,
            s[0]->arch_opcode());
  EXPECT_EQ(3U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(2)));
}

TEST_P(TurboshaftInstructionSelectorDotTest, I32x4AddWithDotI8x16OnRight) {
  if (!CpuFeatures::IsSupported(DOTPROD)) return;

  const bool is_unsigned = GetParam();
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> dot = is_unsigned
                       ? m.I32x4DotI8x16U(m.Parameter(1), m.Parameter(2))
                       : m.I32x4DotI8x16S(m.Parameter(1), m.Parameter(2));
  m.Return(m.I32x4Add(m.Parameter(0), dot));
  Stream s = m.Build();

  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(is_unsigned ? kArm64I32x4DotI8x16AddU : kArm64I32x4DotI8x16AddS,
            s[0]->arch_opcode());
  EXPECT_EQ(3U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(2)));
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorDotTest,
                         ::testing::Bool());

TEST_F(TurboshaftInstructionSelectorTest, I16x8DotI8x16I7x16S) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> dot = m.I16x8DotI8x16I7x16S(m.Parameter(0), m.Parameter(1));
  m.Return(dot);
  Stream s = m.Build();
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));

  EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
  EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  EXPECT_EQ(2U, s[1]->InputCount());
  EXPECT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[1]->InputAt(1)));

  EXPECT_EQ(kArm64IAddp, s[2]->arch_opcode());
  EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
  EXPECT_EQ(2U, s[2]->InputCount());
  EXPECT_EQ(1U, s[2]->OutputCount());
  EXPECT_EQ(s.ToVreg(s[2]->InputAt(0)), s.ToVreg(s[0]->Output()));
  EXPECT_EQ(s.ToVreg(s[2]->InputAt(1)), s.ToVreg(s[1]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, I32x4DotI16x8S) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> dot = m.I32x4DotI16x8S(m.Parameter(0), m.Parameter(1));
  m.Return(dot);
  Stream s = m.Build();
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));

  EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  EXPECT_EQ(2U, s[1]->InputCount());
  EXPECT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[1]->InputAt(1)));

  EXPECT_EQ(kArm64IAddp, s[2]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
  EXPECT_EQ(2U, s[2]->InputCount());
  EXPECT_EQ(1U, s[2]->OutputCount());
  EXPECT_EQ(s.ToVreg(s[2]->InputAt(0)), s.ToVreg(s[0]->Output()));
  EXPECT_EQ(s.ToVreg(s[2]->InputAt(1)), s.ToVreg(s[1]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, I32x4AddTwoDotI16x8S) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> dot0 = m.I32x4DotI16x8S(m.Parameter(0), m.Parameter(1));
  V<Simd128> dot1 = m.I32x4DotI16x8S(m.Parameter(2), m.Parameter(3));
  m.Return(m.I32x4Add(dot0, dot1));
  Stream s = m.Build();
  ASSERT_EQ(5U, s.size());

  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));

  EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[1]->InputAt(1)));

  EXPECT_EQ(kArm64Smlal, s[2]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[2]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[2]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(m.Parameter(3)), s.ToVreg(s[2]->InputAt(2)));

  EXPECT_EQ(kArm64Smlal2, s[3]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[3]->opcode())));
  EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[3]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[3]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(m.Parameter(3)), s.ToVreg(s[3]->InputAt(2)));

  EXPECT_EQ(kArm64IAddp, s[4]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[4]->opcode())));
  EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[4]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[3]->Output()), s.ToVreg(s[4]->InputAt(1)));
}

TEST_F(TurboshaftInstructionSelectorTest,
       I32x4AddDotI16x8SWithAllExtMulVariants) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> p0 = m.Parameter(0);
  V<Simd128> p1 = m.Parameter(1);
  V<Simd128> p2 = m.Parameter(2);
  V<Simd128> dot0 = m.I32x4DotI16x8S(p0, p1);
  V<Simd128> dot1 = m.I32x4DotI16x8S(p1, p2);
  V<Simd128> extmul_lo_s = m.I32x4ExtMulLowI16x8S(p0, p1);
  V<Simd128> extmul_hi_s = m.I32x4ExtMulHighI16x8S(p1, p2);
  V<Simd128> extmul_lo_u = m.I32x4ExtMulLowI16x8U(p0, p2);
  V<Simd128> extmul_hi_u = m.I32x4ExtMulHighI16x8U(p1, p2);
  V<Simd128> sum_dots = m.I32x4Add(dot0, dot1);
  V<Simd128> sum_muls = m.I32x4Add(m.I32x4Add(extmul_lo_s, extmul_hi_s),
                                   m.I32x4Add(extmul_lo_u, extmul_hi_u));
  V<Simd128> res = m.I32x4Add(sum_dots, sum_muls);
  m.Return(res);
  Stream s = m.Build();

  ASSERT_EQ(9U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
  EXPECT_EQ(kArm64Smlal, s[2]->arch_opcode());
  EXPECT_EQ(kArm64Smlal2, s[3]->arch_opcode());
  EXPECT_EQ(kArm64IAddp, s[4]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[4]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[3]->Output()), s.ToVreg(s[4]->InputAt(1)));

  EXPECT_EQ(kArm64Smlal, s[5]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[4]->Output()), s.ToVreg(s[5]->InputAt(0)));

  EXPECT_EQ(kArm64Smlal2, s[6]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[5]->Output()), s.ToVreg(s[6]->InputAt(0)));

  EXPECT_EQ(kArm64Umlal, s[7]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[6]->Output()), s.ToVreg(s[7]->InputAt(0)));

  EXPECT_EQ(kArm64Umlal2, s[8]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[7]->Output()), s.ToVreg(s[8]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(res), s.ToVreg(s[8]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest,
       I32x4AddDotI16x8SChainWithAccAndExtMul) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> acc = m.Parameter(0);
  V<Simd128> dot0 = m.I32x4DotI16x8S(m.Parameter(1), m.Parameter(2));
  V<Simd128> dot1 = m.I32x4DotI16x8S(m.Parameter(2), m.Parameter(3));
  V<Simd128> dot2 = m.I32x4DotI16x8S(m.Parameter(1), m.Parameter(3));
  V<Simd128> extmul_lo = m.I32x4ExtMulLowI16x8S(m.Parameter(1), m.Parameter(2));
  V<Simd128> extmul_hi =
      m.I32x4ExtMulHighI16x8U(m.Parameter(2), m.Parameter(3));
  V<Simd128> sum_dots =
      m.I32x4Add(m.I32x4Add(m.I32x4Add(acc, dot0), dot1), dot2);
  V<Simd128> sum_muls = m.I32x4Add(extmul_lo, extmul_hi);
  m.Return(m.I32x4Add(sum_dots, sum_muls));
  Stream s = m.Build();

  ASSERT_EQ(10U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
  EXPECT_EQ(kArm64Smlal, s[2]->arch_opcode());
  EXPECT_EQ(kArm64Smlal2, s[3]->arch_opcode());
  EXPECT_EQ(kArm64Smlal, s[4]->arch_opcode());
  EXPECT_EQ(kArm64Smlal2, s[5]->arch_opcode());
  EXPECT_EQ(kArm64IAddp, s[6]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[4]->Output()), s.ToVreg(s[6]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[5]->Output()), s.ToVreg(s[6]->InputAt(1)));

  EXPECT_EQ(kArm64Smlal, s[7]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[6]->Output()), s.ToVreg(s[7]->InputAt(0)));

  EXPECT_EQ(kArm64Umlal2, s[8]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[7]->Output()), s.ToVreg(s[8]->InputAt(0)));

  EXPECT_EQ(kArm64IAdd, s[9]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[8]->Output()), s.ToVreg(s[9]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(acc), s.ToVreg(s[9]->InputAt(1)));
}

TEST_F(TurboshaftInstructionSelectorTest,
       I32x4AddDotI16x8SLongChainSplitsIntoFusedGroups) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> p0 = m.Parameter(0);
  V<Simd128> p1 = m.Parameter(1);
  V<Simd128> p2 = m.Parameter(2);
  // Left-associative chain of 10 dot products added to `p0` (exceeding
  // kMaxDotProducts = 6 and kMaxVisitedAdds = 8). The top 6 dot products fuse
  // at the root, and the remaining prefix of 4 dot products + `p0` stays intact
  // and fuses as a second group when visited.
  V<Simd128> sum = p0;
  for (int i = 0; i < 10; ++i) {
    sum = m.I32x4Add(sum, m.I32x4DotI16x8S(p1, p2));
  }
  m.Return(sum);
  Stream s = m.Build();

  // Group 1 (4 dots + p0): 2*4 + 1 (IAddp) + 1 (IAdd) = 10 instructions.
  // Group 2 (6 dots + Group 1): 2*6 + 1 (IAddp) + 1 (IAdd) = 14 instructions.
  ASSERT_EQ(24U, s.size());
  EXPECT_EQ(kArm64IAddp, s[8]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[9]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[8]->Output()), s.ToVreg(s[9]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[9]->InputAt(1)));

  EXPECT_EQ(kArm64IAddp, s[22]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[23]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[22]->Output()), s.ToVreg(s[23]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[9]->Output()), s.ToVreg(s[23]->InputAt(1)));
}

TEST_F(TurboshaftInstructionSelectorTest, I32x4AddDotI16x8SMultiUseNotFused) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128());
  V<Simd128> shared = m.I32x4DotI16x8S(m.Parameter(0), m.Parameter(1));
  V<Simd128> dot1 = m.I32x4DotI16x8S(m.Parameter(1), m.Parameter(2));
  V<Simd128> dot2 = m.I32x4DotI16x8S(m.Parameter(0), m.Parameter(2));
  m.Return(m.I32x4Add(m.I32x4Add(m.I32x4Add(shared, dot1), dot2), shared));
  Stream s = m.Build();

  // `shared` has two uses, so it is computed once (Smull + Smull2 + IAddp) and
  // added twice as a normal addend, while `dot1` and `dot2` are fused
  // (Smull + Smull2 + Smlal + Smlal2 + IAddp).
  ASSERT_EQ(10U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Smull2, s[1]->arch_opcode());
  EXPECT_EQ(kArm64IAddp, s[2]->arch_opcode());
  EXPECT_EQ(kArm64Smull, s[3]->arch_opcode());
  EXPECT_EQ(kArm64Smull2, s[4]->arch_opcode());
  EXPECT_EQ(kArm64Smlal, s[5]->arch_opcode());
  EXPECT_EQ(kArm64Smlal2, s[6]->arch_opcode());
  EXPECT_EQ(kArm64IAddp, s[7]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[8]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[9]->arch_opcode());
}

TEST_F(TurboshaftInstructionSelectorTest,
       I32x4AddDotI16x8SPreservesBalancedNonDotSubtree) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> p0 = m.Parameter(0);
  V<Simd128> p1 = m.Parameter(1);
  V<Simd128> p2 = m.Parameter(2);
  V<Simd128> p3 = m.Parameter(3);
  V<Simd128> dots =
      m.I32x4Add(m.I32x4DotI16x8S(p0, p1), m.I32x4DotI16x8S(p2, p3));
  V<Simd128> non_dots = m.I32x4Add(m.I32x4Add(p0, p1), m.I32x4Add(p2, p3));
  m.Return(m.I32x4Add(dots, non_dots));
  Stream s = m.Build();

  // `non_dots` has no fusable leaves, so its balanced tree of 3 `IAdd`s is
  // preserved and added once to the fused dot-product sum (5 instructions +
  // 4 `IAdd`s = 9 instructions total), with the final `IAdd` combining `dots`
  // (`s[7]`) and `non_dots` (`s[2]`).
  ASSERT_EQ(9U, s.size());
  EXPECT_EQ(kArm64IAdd, s[0]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[1]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[2]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[2]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[2]->InputAt(1)));

  EXPECT_EQ(kArm64Smull, s[3]->arch_opcode());
  EXPECT_EQ(kArm64Smull2, s[4]->arch_opcode());
  EXPECT_EQ(kArm64Smlal, s[5]->arch_opcode());
  EXPECT_EQ(kArm64Smlal2, s[6]->arch_opcode());
  EXPECT_EQ(kArm64IAddp, s[7]->arch_opcode());

  EXPECT_EQ(kArm64IAdd, s[8]->arch_opcode());
  EXPECT_EQ(s.ToVreg(s[7]->Output()), s.ToVreg(s[8]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[8]->InputAt(1)));
}

TEST_F(TurboshaftInstructionSelectorTest, AddReduce) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128());
    V<Simd128> reduce = m.I8x16AddReduce(m.Parameter(0));
    m.Return(reduce);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAddv, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128());
    V<Simd128> reduce = m.I16x8AddReduce(m.Parameter(0));
    m.Return(reduce);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAddv, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128());
    V<Simd128> reduce = m.I32x4AddReduce(m.Parameter(0));
    m.Return(reduce);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAddv, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Simd128());
    V<Simd128> reduce = m.I64x2AddReduce(m.Parameter(0));
    m.Return(reduce);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAddpScalar, s[0]->arch_opcode());
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Float32(), MachineType::Simd128());
    V<Simd128> reduce = m.F32x4AddReduce(m.Parameter(0));
    m.Return(reduce);
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64FAddp, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kArm64FAddpScalar, s[1]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(1U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Float64(), MachineType::Simd128());
    V<Simd128> reduce = m.F64x2AddReduce(m.Parameter(0));
    m.Return(reduce);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64FAddpScalar, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, I64x2MulSVE2) {
  if (!CpuFeatures::IsSupported(SVE2) || CpuFeatures::vlenb() != kSimd128Size) {
    GTEST_SKIP() << "Requires a 128-bit SVE vector-length";
  }

  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> lhs = m.Parameter<Simd128>(0);
  V<Simd128> rhs = m.Parameter<Simd128>(1);
  V<Simd128> prod = m.Simd128Binop(lhs, rhs, Simd128BinopOp::Kind::kI64x2Mul);
  m.Return(prod);
  Stream s = m.Build(SVE2);

  ASSERT_EQ(1U, s.size());

  EXPECT_EQ(kArm64IMul, s[0]->arch_opcode());
  EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(lhs), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(rhs), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(prod), s.ToVreg(s[0]->Output()));

  return;
}

TEST_F(TurboshaftInstructionSelectorTest, I64x2Mul) {
  StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> lhs = m.Parameter<Simd128>(0);
  V<Simd128> rhs = m.Parameter<Simd128>(1);
  V<Simd128> prod = m.Simd128Binop(lhs, rhs, Simd128BinopOp::Kind::kI64x2Mul);
  m.Return(prod);
  Stream s = m.Build();

  ASSERT_EQ(7U, s.size());

  EXPECT_EQ(kArm64S128Rev64, s[0]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  ASSERT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(rhs), s.ToVreg(s[0]->InputAt(0)));

  EXPECT_EQ(kArm64IMul, s[1]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  ASSERT_EQ(2U, s[1]->InputCount());
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(lhs), s.ToVreg(s[1]->InputAt(1)));

  EXPECT_EQ(kArm64S128ExtractNarrow, s[2]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
  EXPECT_EQ(64, VectorLengthBits(VectorLengthField::decode(s[2]->opcode())));
  ASSERT_EQ(1U, s[2]->InputCount());
  EXPECT_EQ(s.ToVreg(lhs), s.ToVreg(s[2]->InputAt(0)));

  EXPECT_EQ(kArm64IAddp, s[3]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[3]->opcode())));
  ASSERT_EQ(2U, s[3]->InputCount());
  EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[3]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[3]->InputAt(1)));

  EXPECT_EQ(kArm64S128ExtractNarrow, s[4]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[4]->opcode())));
  EXPECT_EQ(64, VectorLengthBits(VectorLengthField::decode(s[4]->opcode())));
  ASSERT_EQ(1U, s[4]->InputCount());
  EXPECT_EQ(s.ToVreg(rhs), s.ToVreg(s[4]->InputAt(0)));

  EXPECT_EQ(kArm64IShll, s[5]->arch_opcode());
  EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[5]->opcode())));
  ASSERT_EQ(1U, s[5]->InputCount());
  EXPECT_EQ(s.ToVreg(s[3]->Output()), s.ToVreg(s[5]->InputAt(0)));

  EXPECT_EQ(kArm64Umlal, s[6]->arch_opcode());
  EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[6]->opcode())));
  ASSERT_EQ(3U, s[6]->InputCount());
  EXPECT_EQ(s.ToVreg(s[5]->Output()), s.ToVreg(s[6]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[4]->Output()), s.ToVreg(s[6]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[6]->InputAt(2)));
  ASSERT_EQ(1U, s[6]->OutputCount());
  EXPECT_EQ(s.ToVreg(prod), s.ToVreg(s[6]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, I64x2MulMixedSignExtensions) {
  using Kind = Simd128UnaryOp::Kind;
  for (bool high : {false, true}) {
    for (bool swap_operands : {false, true}) {
      StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                      MachineType::Simd128());
      V<Simd128> signed_input = m.Parameter(0);
      V<Simd128> unsigned_input = m.Parameter(1);
      V<Simd128> signed_ext =
          m.Simd128Unary(signed_input, high ? Kind::kI64x2SConvertI32x4High
                                            : Kind::kI64x2SConvertI32x4Low);
      V<Simd128> unsigned_ext =
          m.Simd128Unary(unsigned_input, high ? Kind::kI64x2UConvertI32x4High
                                              : Kind::kI64x2UConvertI32x4Low);
      V<Simd128> product = swap_operands ? m.I64x2Mul(unsigned_ext, signed_ext)
                                         : m.I64x2Mul(signed_ext, unsigned_ext);
      m.Return(product);
      Stream s = m.Build();

      ASSERT_EQ(4U, s.size());

      EXPECT_EQ(kArm64IShrS, s[0]->arch_opcode());
      EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
      ASSERT_EQ(2U, s[0]->InputCount());
      ASSERT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(s.ToVreg(unsigned_input), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(31, s.ToInt32(s[0]->InputAt(1)));

      EXPECT_EQ(kArm64S128And, s[1]->arch_opcode());
      ASSERT_EQ(2U, s[1]->InputCount());
      ASSERT_EQ(1U, s[1]->OutputCount());
      EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(signed_input), s.ToVreg(s[1]->InputAt(1)));

      EXPECT_EQ(high ? kArm64IShll2 : kArm64IShll, s[2]->arch_opcode());
      EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
      ASSERT_EQ(1U, s[2]->InputCount());
      ASSERT_EQ(1U, s[2]->OutputCount());
      EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[2]->InputAt(0)));

      EXPECT_EQ(high ? kArm64Smlal2 : kArm64Smlal, s[3]->arch_opcode());
      EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[3]->opcode())));
      ASSERT_EQ(3U, s[3]->InputCount());
      ASSERT_EQ(1U, s[3]->OutputCount());
      EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[3]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(signed_input), s.ToVreg(s[3]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(unsigned_input), s.ToVreg(s[3]->InputAt(2)));
      EXPECT_EQ(s.ToVreg(product), s.ToVreg(s[3]->Output()));
      EXPECT_TRUE(s.IsSameAsInput(s[3]->Output(), 0));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ExtractLaneZero) {
  {
    StreamBuilder m(this, MachineType::Float32(), MachineType::Simd128());
    m.Return(m.F16x8ExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Float32(), MachineType::Simd128());
    m.Return(m.F32x4ExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(0U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Float64(), MachineType::Simd128());
    m.Return(m.F64x2ExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(0U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128());
    m.Return(m.I8x16UExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128());
    m.Return(m.I16x8SExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128());
    m.Return(m.I32x4ExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Simd128());
    m.Return(m.I64x2ExtractLane(m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ReplaceLaneZero) {
  constexpr uint8_t zero_data[kSimd128Size] = {0};
  constexpr uint8_t non_zero_data[kSimd128Size] = {1};
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Float32());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.F16x8ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Float32());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.F32x4ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(kArm64Float32Move, s[0]->arch_opcode());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Float32());
    OpIndex zero = m.Simd128Constant(non_zero_data);
    m.Return(m.F32x4ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Float64());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.F64x2ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(kArm64Float64Move, s[0]->arch_opcode());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Int32());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.I8x16ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Int32());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.I16x8ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Int32());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.I32x4ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(kArm64Float32MoveU32, s[0]->arch_opcode());
  }
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Int64());
    OpIndex zero = m.Simd128Constant(zero_data);
    m.Return(m.I64x2ReplaceLane(zero, m.Parameter(0), 0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(kArm64Float64MoveU64, s[0]->arch_opcode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, I32x4AddPairwise) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Simd128(),
                  MachineType::Simd128());
  V<Simd128> reduce = m.I32x4AddPairwise(m.Parameter(0), m.Parameter(1));
  m.Return(reduce);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64IAddp, s[0]->arch_opcode());
  EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(1U, s[0]->OutputCount());
}

namespace {

struct HalvingAddTestCase {
  const char* halving_add_name;
  Simd128BinopOp::Kind add_kind;
  Simd128ShiftOp::Kind shift_kind;
  LaneSize lane_size;
  int lane_bits;
  ArchOpcode expected_opcode;
};

constexpr HalvingAddTestCase kHalvingAddCases[] = {
    {"i8x16_signed", Simd128BinopOp::Kind::kI8x16Add,
     Simd128ShiftOp::Kind::kI8x16ShrS, LaneSize::kL8, 8, kArm64Shadd},
    {"i8x16_unsigned", Simd128BinopOp::Kind::kI8x16Add,
     Simd128ShiftOp::Kind::kI8x16ShrU, LaneSize::kL8, 8, kArm64Uhadd},
    {"i16x8_signed", Simd128BinopOp::Kind::kI16x8Add,
     Simd128ShiftOp::Kind::kI16x8ShrS, LaneSize::kL16, 16, kArm64Shadd},
    {"i16x8_unsigned", Simd128BinopOp::Kind::kI16x8Add,
     Simd128ShiftOp::Kind::kI16x8ShrU, LaneSize::kL16, 16, kArm64Uhadd},
    {"i32x4_signed", Simd128BinopOp::Kind::kI32x4Add,
     Simd128ShiftOp::Kind::kI32x4ShrS, LaneSize::kL32, 32, kArm64Shadd},
    {"i32x4_unsigned", Simd128BinopOp::Kind::kI32x4Add,
     Simd128ShiftOp::Kind::kI32x4ShrU, LaneSize::kL32, 32, kArm64Uhadd},
};

}  // namespace

TEST_F(TurboshaftInstructionSelectorTest, Simd128HalvingAddWithXor) {
  // Test signed and unsigned-shift half-add for 16x8, 8x16 and 4x32-bit lanes
  for (const HalvingAddTestCase& c : kHalvingAddCases) {
    SCOPED_TRACE(c.halving_add_name);
    // Use ADD|XOR|AND bits to show which order the operands are in
    // (a & b) + ((a ^ b) >> 1) has 8 possible commutations for the 3 operations
    for (int comms = 0; comms < 8; ++comms) {
      SCOPED_TRACE(comms);
      // Test for the 3 shifts that are 1 when modulo the lane width
      for (int shift : {1, c.lane_bits + 1, 1 - c.lane_bits}) {
        SCOPED_TRACE(shift);
        StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                        MachineType::Simd128());

        OpIndex lhs = m.Parameter(0);
        OpIndex rhs = m.Parameter(1);

        OpIndex and_lhs = (comms & 1) ? rhs : lhs;
        OpIndex and_rhs = (comms & 1) ? lhs : rhs;
        OpIndex xor_lhs = (comms & 2) ? rhs : lhs;
        OpIndex xor_rhs = (comms & 2) ? lhs : rhs;

        // Check the AND, XOR and ADD operand orderings
        V<Simd128> and_node =
            m.Simd128Binop(and_lhs, and_rhs, Simd128BinopOp::Kind::kS128And);
        V<Simd128> xor_node =
            m.Simd128Binop(xor_lhs, xor_rhs, Simd128BinopOp::Kind::kS128Xor);
        V<Simd128> shift_node = m.Simd128Shift(
            xor_node, m.Word32Constant(static_cast<uint32_t>(shift)),
            c.shift_kind);
        V<Simd128> result =
            (comms & 4) ? m.Simd128Binop(shift_node, and_node, c.add_kind)
                        : m.Simd128Binop(and_node, shift_node, c.add_kind);
        m.Return(result);

        Stream s = m.Build();

        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(c.expected_opcode, s[0]->arch_opcode());
        EXPECT_EQ(c.lane_size, LaneSizeField::decode(s[0]->opcode()));
        ASSERT_EQ(2U, s[0]->InputCount());
        ASSERT_EQ(1U, s[0]->OutputCount());

        EXPECT_EQ(s.ToVreg(and_lhs), s.ToVreg(s[0]->InputAt(0)));
        EXPECT_EQ(s.ToVreg(and_rhs), s.ToVreg(s[0]->InputAt(1)));
        EXPECT_EQ(s.ToVreg(result), s.ToVreg(s[0]->OutputAt(0)));
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Simd128HalvingAddWithMismatchedOperands) {
  // Test that sharing even one operand should avoid a half-add optimization.
  for (const HalvingAddTestCase& c : kHalvingAddCases) {
    SCOPED_TRACE(c.halving_add_name);
    // Make the shared input either lhs (0) or rhs (1).
    for (int shared_input : {0, 1}) {
      SCOPED_TRACE(shared_input);
      for (int comms = 0; comms < 8; ++comms) {
        SCOPED_TRACE(comms);
        StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                        MachineType::Simd128(), MachineType::Simd128());
        OpIndex lhs = m.Parameter(0);
        OpIndex rhs = m.Parameter(1);
        OpIndex other = m.Parameter(2);
        OpIndex shared = m.Parameter(shared_input);

        V<Simd128> and_node =
            m.Simd128Binop((comms & 1) ? rhs : lhs, (comms & 1) ? lhs : rhs,
                           Simd128BinopOp::Kind::kS128And);
        V<Simd128> xor_node = m.Simd128Binop((comms & 2) ? other : shared,
                                             (comms & 2) ? shared : other,
                                             Simd128BinopOp::Kind::kS128Xor);
        V<Simd128> shift_node =
            m.Simd128Shift(xor_node, m.Word32Constant(1), c.shift_kind);
        m.Return((comms & 4)
                     ? m.Simd128Binop(shift_node, and_node, c.add_kind)
                     : m.Simd128Binop(and_node, shift_node, c.add_kind));

        Stream s = m.Build();
        ASSERT_GT(s.size(), 0U);
        for (size_t i = 0; i < s.size(); ++i) {
          EXPECT_NE(kArm64Shadd, s[i]->arch_opcode());
          EXPECT_NE(kArm64Uhadd, s[i]->arch_opcode());
        }
      }
    }
  }
}

namespace {

struct SIMDMulDPInst {
  const char* mul_constructor_name;
  TSBinop mul_operator;
  TSBinop add_operator;
  TSBinop sub_operator;
  ArchOpcode multiply_add_arch_opcode;
  ArchOpcode multiply_sub_arch_opcode;
  MachineType machine_type;
  const int lane_size;
};

std::ostream& operator<<(std::ostream& os, const SIMDMulDPInst& inst) {
  return os << inst.mul_constructor_name;
}

}  // namespace

static const SIMDMulDPInst kSIMDMulDPInstructions[] = {
    {"I32x4Mul", TSBinop::kI32x4Mul, TSBinop::kI32x4Add, TSBinop::kI32x4Sub,
     kArm64Mla, kArm64Mls, MachineType::Simd128(), 32},
    {"I16x8Mul", TSBinop::kI16x8Mul, TSBinop::kI16x8Add, TSBinop::kI16x8Sub,
     kArm64Mla, kArm64Mls, MachineType::Simd128(), 16}};

using TurboshaftInstructionSelectorSIMDDPWithSIMDMulTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDMulDPInst>;

TEST_P(TurboshaftInstructionSelectorSIMDDPWithSIMDMulTest, AddWithMul) {
  const SIMDMulDPInst mdpi = GetParam();
  const MachineType type = mdpi.machine_type;
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    m.Return(m.Emit(mdpi.add_operator, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_operator, m.Parameter(0), m.Parameter(1));
    m.Return(m.Emit(mdpi.add_operator, n, m.Parameter(2)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorSIMDDPWithSIMDMulTest, SubWithMul) {
  const SIMDMulDPInst mdpi = GetParam();
  const MachineType type = mdpi.machine_type;
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    m.Return(m.Emit(mdpi.sub_operator, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_sub_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDDPWithSIMDMulTest,
                         ::testing::ValuesIn(kSIMDMulDPInstructions));

namespace {

struct SIMDShrAddInst {
  const char* shradd_constructor_name;
  TSBinop shr_s_operator;
  TSBinop shr_u_operator;
  TSBinop add_operator;
  const int laneSize;
};

std::ostream& operator<<(std::ostream& os, const SIMDShrAddInst& inst) {
  return os << inst.shradd_constructor_name;
}

}  // namespace

static const SIMDShrAddInst kSIMDShrAddInstructions[] = {
    {"I64x2ShrAdd", TSBinop::kI64x2ShrS, TSBinop::kI64x2ShrU,
     TSBinop::kI64x2Add, 64},
    {"I32x4ShrAdd", TSBinop::kI32x4ShrS, TSBinop::kI32x4ShrU,
     TSBinop::kI32x4Add, 32},
    {"I16x8ShrAdd", TSBinop::kI16x8ShrS, TSBinop::kI16x8ShrU,
     TSBinop::kI16x8Add, 16},
    {"I8x16ShrAdd", TSBinop::kI8x16ShrS, TSBinop::kI8x16ShrU,
     TSBinop::kI8x16Add, 8}};

using TurboshaftInstructionSelectorSIMDShrAddTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDShrAddInst>;

TEST_P(TurboshaftInstructionSelectorSIMDShrAddTest, ShrAddS) {
  const SIMDShrAddInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type);
    OpIndex n =
        m.Emit(param.shr_s_operator, m.Parameter(1), m.Int32Constant(1));
    m.Return(m.Emit(param.add_operator, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ssra, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.laneSize,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex n =
        m.Emit(param.shr_s_operator, m.Parameter(0), m.Int32Constant(1));
    m.Return(m.Emit(param.add_operator, n, m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ssra, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.laneSize,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorSIMDShrAddTest, ShrAddU) {
  const SIMDShrAddInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type);
    OpIndex n =
        m.Emit(param.shr_u_operator, m.Parameter(1), m.Int32Constant(1));
    m.Return(m.Emit(param.add_operator, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Usra, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.laneSize,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex n =
        m.Emit(param.shr_u_operator, m.Parameter(0), m.Int32Constant(1));
    m.Return(m.Emit(param.add_operator, n, m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Usra, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.laneSize,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDShrAddTest,
                         ::testing::ValuesIn(kSIMDShrAddInstructions));

namespace {
struct SIMDAddExtMulInst {
  const char* mul_constructor_name;
  TSBinop mul_operator;
  TSBinop add_operator;
  Simd128ShiftOp::Kind shl_operator;
  ArchOpcode multiply_add_arch_opcode;
  MachineType machine_type;
  int lane_size;
};
}  // namespace

static const SIMDAddExtMulInst kSimdAddExtMulInstructions[] = {
    {"I16x8ExtMulLowI8x16S", TSBinop::kI16x8ExtMulLowI8x16S, TSBinop::kI16x8Add,
     Simd128ShiftOp::Kind::kI16x8Shl, kArm64Smlal, MachineType::Simd128(), 16},
    {"I16x8ExtMulHighI8x16S", TSBinop::kI16x8ExtMulHighI8x16S,
     TSBinop::kI16x8Add, Simd128ShiftOp::Kind::kI16x8Shl, kArm64Smlal2,
     MachineType::Simd128(), 16},
    {"I16x8ExtMulLowI8x16U", TSBinop::kI16x8ExtMulLowI8x16U, TSBinop::kI16x8Add,
     Simd128ShiftOp::Kind::kI16x8Shl, kArm64Umlal, MachineType::Simd128(), 16},
    {"I16x8ExtMulHighI8x16U", TSBinop::kI16x8ExtMulHighI8x16U,
     TSBinop::kI16x8Add, Simd128ShiftOp::Kind::kI16x8Shl, kArm64Umlal2,
     MachineType::Simd128(), 16},
    {"I32x4ExtMulLowI16x8S", TSBinop::kI32x4ExtMulLowI16x8S, TSBinop::kI32x4Add,
     Simd128ShiftOp::Kind::kI32x4Shl, kArm64Smlal, MachineType::Simd128(), 32},
    {"I32x4ExtMulHighI16x8S", TSBinop::kI32x4ExtMulHighI16x8S,
     TSBinop::kI32x4Add, Simd128ShiftOp::Kind::kI32x4Shl, kArm64Smlal2,
     MachineType::Simd128(), 32},
    {"I32x4ExtMulLowI16x8U", TSBinop::kI32x4ExtMulLowI16x8U, TSBinop::kI32x4Add,
     Simd128ShiftOp::Kind::kI32x4Shl, kArm64Umlal, MachineType::Simd128(), 32},
    {"I32x4ExtMulHighI16x8U", TSBinop::kI32x4ExtMulHighI16x8U,
     TSBinop::kI32x4Add, Simd128ShiftOp::Kind::kI32x4Shl, kArm64Umlal2,
     MachineType::Simd128(), 32},
    {"I64x2ExtMulLowI32x4S", TSBinop::kI64x2ExtMulLowI32x4S, TSBinop::kI64x2Add,
     Simd128ShiftOp::Kind::kI64x2Shl, kArm64Smlal, MachineType::Simd128(), 64},
    {"I64x2ExtMulHighI32x4S", TSBinop::kI64x2ExtMulHighI32x4S,
     TSBinop::kI64x2Add, Simd128ShiftOp::Kind::kI64x2Shl, kArm64Smlal2,
     MachineType::Simd128(), 64},
    {"I64x2ExtMulLowI32x4U", TSBinop::kI64x2ExtMulLowI32x4U, TSBinop::kI64x2Add,
     Simd128ShiftOp::Kind::kI64x2Shl, kArm64Umlal, MachineType::Simd128(), 64},
    {"I64x2ExtMulHighI32x4U", TSBinop::kI64x2ExtMulHighI32x4U,
     TSBinop::kI64x2Add, Simd128ShiftOp::Kind::kI64x2Shl, kArm64Umlal2,
     MachineType::Simd128(), 64}};

using TurboshaftInstructionSelectorSIMDAddExtMulTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDAddExtMulInst>;

// TODO(zhin): This can be merged with InstructionSelectorSIMDDPWithSIMDMulTest
// once sub+extmul matching is implemented.
TEST_P(TurboshaftInstructionSelectorSIMDAddExtMulTest, AddExtMul) {
  const SIMDAddExtMulInst mdpi = GetParam();
  const MachineType type = mdpi.machine_type;
  {
    // Test Add(x, ExtMul(y, z)).
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    m.Return(m.Emit(mdpi.add_operator, m.Parameter(0), n));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    // Test Add(ExtMul(y, z), x), making sure it's commutative.
    StreamBuilder m(this, type, type, type, type);
    OpIndex n = m.Emit(mdpi.mul_operator, m.Parameter(0), m.Parameter(1));
    m.Return(m.Emit(mdpi.add_operator, n, m.Parameter(2)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    // Test Add(acc, Shl(ExtMul(y, z), 1)) -> 2x mlal.
    StreamBuilder m(this, type, type, type, type);
    V<Simd128> mul = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    V<Simd128> doubled =
        m.Simd128Shift(mul, m.Int32Constant(1), mdpi.shl_operator);
    m.Return(m.Emit(mdpi.add_operator, m.Parameter(0), doubled));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[1]->arch_opcode());
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(mdpi.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  }
  {
    // Test commutative Add(Shl(ExtMul(y, z), 1 + lane_size), acc) -> 2x mlal.
    StreamBuilder m(this, type, type, type, type);
    V<Simd128> mul = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    V<Simd128> doubled = m.Simd128Shift(
        mul, m.Int32Constant(1 + mdpi.lane_size), mdpi.shl_operator);
    m.Return(m.Emit(mdpi.add_operator, doubled, m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(mdpi.multiply_add_arch_opcode, s[1]->arch_opcode());
  }
  {
    // Test Add(acc, Shl(ExtMul(y, z), 2)) must NOT fuse to 2x mlal.
    StreamBuilder m(this, type, type, type, type);
    V<Simd128> mul = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    V<Simd128> shifted =
        m.Simd128Shift(mul, m.Int32Constant(2), mdpi.shl_operator);
    m.Return(m.Emit(mdpi.add_operator, m.Parameter(0), shifted));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64IShl, s[1]->arch_opcode());
    EXPECT_EQ(kArm64IAdd, s[2]->arch_opcode());
  }
  {
    // Test multi-use ExtMul is NOT fused into Shl(ExtMul, 1) + Add.
    StreamBuilder m(this, type, type, type, type);
    V<Simd128> mul = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    V<Simd128> doubled =
        m.Simd128Shift(mul, m.Int32Constant(1), mdpi.shl_operator);
    V<Simd128> sum = m.Emit(mdpi.add_operator, m.Parameter(0), doubled);
    m.Return(m.S128Xor(sum, mul));
    Stream s = m.Build();
    // The shift by one is selected as an addition.
    ASSERT_EQ(4U, s.size());
    EXPECT_EQ(kArm64IAdd, s[1]->arch_opcode());
    EXPECT_EQ(kArm64IAdd, s[2]->arch_opcode());
  }
  {
    // Test Add(ExtMul(y, z), ExtMul(y, z)) is NOT fused.
    StreamBuilder m(this, type, type, type, type);
    V<Simd128> mul = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    m.Return(m.Emit(mdpi.add_operator, mul, mul));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64IAdd, s[1]->arch_opcode());
  }
  {
    // Test Add(Shl(ExtMul(y, z), 1), Shl(ExtMul(y, z), 1)) is NOT fused.
    StreamBuilder m(this, type, type, type, type);
    V<Simd128> mul = m.Emit(mdpi.mul_operator, m.Parameter(1), m.Parameter(2));
    V<Simd128> doubled =
        m.Simd128Shift(mul, m.Int32Constant(1), mdpi.shl_operator);
    m.Return(m.Emit(mdpi.add_operator, doubled, doubled));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64IAdd, s[1]->arch_opcode());
    EXPECT_EQ(kArm64IAdd, s[2]->arch_opcode());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDAddExtMulTest,
                         ::testing::ValuesIn(kSimdAddExtMulInstructions));

TEST_F(TurboshaftInstructionSelectorTest, AddShlExtMulWithOtherLaneSize) {
  // The shift has to double the lanes that the addition accumulates.
  const MachineType type = MachineType::Simd128();
  StreamBuilder m(this, type, type, type, type);
  V<Simd128> mul =
      m.Emit(TSBinop::kI64x2ExtMulLowI32x4U, m.Parameter(1), m.Parameter(2));
  V<Simd128> shifted =
      m.Simd128Shift(mul, m.Int32Constant(1), Simd128ShiftOp::Kind::kI32x4Shl);
  m.Return(m.Emit(TSBinop::kI64x2Add, m.Parameter(0), shifted));
  Stream s = m.Build();
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArm64IAdd, s[1]->arch_opcode());
  EXPECT_EQ(kArm64IAdd, s[2]->arch_opcode());
}

struct SIMDMulDupInst {
  const uint8_t shuffle[16];
  int32_t lane;
  int shuffle_input_index;
};

const SIMDMulDupInst kSIMDF32x4MulDuplInstructions[] = {
    {
        {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3},
        0,
        0,
    },
    {
        {4, 5, 6, 7, 4, 5, 6, 7, 4, 5, 6, 7, 4, 5, 6, 7},
        1,
        0,
    },
    {
        {8, 9, 10, 11, 8, 9, 10, 11, 8, 9, 10, 11, 8, 9, 10, 11},
        2,
        0,
    },
    {
        {12, 13, 14, 15, 12, 13, 14, 15, 12, 13, 14, 15, 12, 13, 14, 15},
        3,
        0,
    },
    {
        {16, 17, 18, 19, 16, 17, 18, 19, 16, 17, 18, 19, 16, 17, 18, 19},
        0,
        1,
    },
    {
        {20, 21, 22, 23, 20, 21, 22, 23, 20, 21, 22, 23, 20, 21, 22, 23},
        1,
        1,
    },
    {
        {24, 25, 26, 27, 24, 25, 26, 27, 24, 25, 26, 27, 24, 25, 26, 27},
        2,
        1,
    },
    {
        {28, 29, 30, 31, 28, 29, 30, 31, 28, 29, 30, 31, 28, 29, 30, 31},
        3,
        1,
    },
};

using TurboshaftInstructionSelectorSimdF32x4MulWithDupTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDMulDupInst>;

TEST_P(TurboshaftInstructionSelectorSimdF32x4MulWithDupTest, MulWithDup) {
  const SIMDMulDupInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex shuffle =
        m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                         Simd128ShuffleOp::Kind::kI8x16, param.shuffle);
    m.Return(m.F32x4Mul(m.Parameter(2), shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64FMulElement, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.lane, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(param.shuffle_input_index)),
              s.ToVreg(s[0]->InputAt(1)));
  }

  // Multiplication operator should be commutative, so test shuffle op as lhs.
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex shuffle =
        m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                         Simd128ShuffleOp::Kind::kI8x16, param.shuffle);
    m.Return(m.F32x4Mul(shuffle, m.Parameter(2)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64FMulElement, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.lane, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(param.shuffle_input_index)),
              s.ToVreg(s[0]->InputAt(1)));
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSimdF32x4MulWithDupTest,
                         ::testing::ValuesIn(kSIMDF32x4MulDuplInstructions));

TEST_F(TurboshaftInstructionSelectorTest, SimdF32x4MulWithDupNegativeTest) {
  const MachineType type = MachineType::Simd128();
  // Check that optimization does not match when the shuffle is not a f32x4.dup.
  const uint8_t mask[kSimd128Size] = {0};
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex shuffle = m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                                       Simd128ShuffleOp::Kind::kI8x16, mask);
    m.Return(m.F32x4Mul(m.Parameter(2), shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    // The shuffle is an i8x16.dup of lane 0.
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(kArm64FMul, s[1]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
}

const SIMDMulDupInst kSIMDF64x2MulDuplInstructions[] = {
    {
        {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7},
        0,
        0,
    },
    {
        {8, 9, 10, 11, 12, 13, 14, 15, 8, 9, 10, 11, 12, 13, 14, 15},
        1,
        0,
    },
    {
        {16, 17, 18, 19, 20, 21, 22, 23, 16, 17, 18, 19, 20, 21, 22, 23},
        0,
        1,
    },
    {
        {24, 25, 26, 27, 28, 29, 30, 31, 24, 25, 26, 27, 28, 29, 30, 31},
        1,
        1,
    },
};

using TurboshaftInstructionSelectorSimdF64x2MulWithDupTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDMulDupInst>;

TEST_P(TurboshaftInstructionSelectorSimdF64x2MulWithDupTest, MulWithDup) {
  const SIMDMulDupInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex shuffle =
        m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                         Simd128ShuffleOp::Kind::kI8x16, param.shuffle);
    m.Return(m.F64x2Mul(m.Parameter(2), shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64FMulElement, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.lane, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(param.shuffle_input_index)),
              s.ToVreg(s[0]->InputAt(1)));
  }

  // Multiplication operator should be commutative, so test shuffle op as lhs.
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex shuffle =
        m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                         Simd128ShuffleOp::Kind::kI8x16, param.shuffle);
    m.Return(m.F64x2Mul(shuffle, m.Parameter(2)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64FMulElement, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(param.lane, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(param.shuffle_input_index)),
              s.ToVreg(s[0]->InputAt(1)));
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSimdF64x2MulWithDupTest,
                         ::testing::ValuesIn(kSIMDF64x2MulDuplInstructions));

TEST_F(TurboshaftInstructionSelectorTest, SimdF64x2MulWithDupNegativeTest) {
  const MachineType type = MachineType::Simd128();
  // Check that optimization does not match when the shuffle is not a f64x2.dup.
  const uint8_t mask[kSimd128Size] = {0};
  {
    StreamBuilder m(this, type, type, type, type);
    OpIndex shuffle = m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                                       Simd128ShuffleOp::Kind::kI8x16, mask);
    m.Return(m.F64x2Mul(m.Parameter(2), shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    // The shuffle is an i8x16.dup of lane 0.
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(kArm64FMul, s[1]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
}

namespace {

struct S128ShuffleInst {
  const char* constructor_name;
  ArchOpcode arch_opcode;
  int lane_size;
  const std::array<uint8_t, kSimd128Size> shuffle;
};

void ExpectS128Tbl1Sequence(const TurboshaftInstructionSelectorTest::Stream& s,
                            size_t start, OpIndex input, int32_t expected_imm0,
                            int32_t expected_imm1, int32_t expected_imm2,
                            int32_t expected_imm3) {
  ASSERT_LE(start + 2, s.size());

  EXPECT_EQ(kArm64S128Const, s[start]->arch_opcode());
  EXPECT_EQ(4U, s[start]->InputCount());
  EXPECT_EQ(1U, s[start]->OutputCount());
  EXPECT_EQ(expected_imm0, s.ToInt32(s[start]->InputAt(0)));
  EXPECT_EQ(expected_imm1, s.ToInt32(s[start]->InputAt(1)));
  EXPECT_EQ(expected_imm2, s.ToInt32(s[start]->InputAt(2)));
  EXPECT_EQ(expected_imm3, s.ToInt32(s[start]->InputAt(3)));

  EXPECT_EQ(kArm64S128Tbl1, s[start + 1]->arch_opcode());
  EXPECT_EQ(2U, s[start + 1]->InputCount());
  EXPECT_EQ(1U, s[start + 1]->OutputCount());
  EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[start + 1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[start]->Output()), s.ToVreg(s[start + 1]->InputAt(1)));
}

void ExpectS128Tbl1SequenceWith64BitMask(
    const TurboshaftInstructionSelectorTest::Stream& s, size_t start,
    OpIndex input, int64_t expected_mask) {
  int32_t mask_lo = static_cast<int32_t>(expected_mask);
  int32_t mask_hi = static_cast<int32_t>(expected_mask >> 32);
  ExpectS128Tbl1Sequence(s, start, input, mask_lo, mask_hi, mask_lo, mask_hi);
}

std::ostream& operator<<(std::ostream& os, const S128ShuffleInst& inst) {
  return os << inst.constructor_name
            << (inst.lane_size > 0 ? "." + std::to_string(inst.lane_size) : "");
}

}  // namespace

const S128ShuffleInst kShuffles[] = {
    {"kArm64S128Rev64",
     kArm64S128Rev64,
     8,  // 8x8Reverse
     {{7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8}}},
    {"kArm64S128UnzipLeft",
     kArm64S128UnzipLeft,
     64,
     {{0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23}}},
    {"kArm64S128UnzipRight",
     kArm64S128UnzipRight,
     64,
     {{8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31}}},
    {"kArm64S128Rev32",
     kArm64S128Rev32,
     8,  // 8x4Reverse
     {{3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12}}},
    {"kArm64S128ZipLeft",
     kArm64S128ZipLeft,
     32,
     {{0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 20, 21, 22, 23}}},
    {"kArm64S128ZipRight",
     kArm64S128ZipRight,
     32,
     {{8, 9, 10, 11, 24, 25, 26, 27, 12, 13, 14, 15, 28, 29, 30, 31}}},
    {"kArm64S128UnzipLeft",
     kArm64S128UnzipLeft,
     32,
     {{0, 1, 2, 3, 8, 9, 10, 11, 16, 17, 18, 19, 24, 25, 26, 27}}},
    {"kArm64S128UnzipRight",
     kArm64S128UnzipRight,
     32,
     {{4, 5, 6, 7, 12, 13, 14, 15, 20, 21, 22, 23, 28, 29, 30, 31}}},
    {"kArm64S128TransposeLeft",
     kArm64S128TransposeLeft,
     32,
     {{0, 1, 2, 3, 16, 17, 18, 19, 8, 9, 10, 11, 24, 25, 26, 27}}},
    {"kArm64S128TransposeRight",
     kArm64S128TransposeRight,
     32,
     {{4, 5, 6, 7, 20, 21, 22, 23, 12, 13, 14, 15, 28, 29, 30, 31}}},
    {"kArm64I8x16Shuffle",
     kArm64I8x16Shuffle,
     0,
     {{0, 1, 16, 17, 16, 17, 0, 1, 4, 5, 20, 21, 6, 7, 22, 23}}},
    {"kArm64S128Rev16",
     kArm64S128Rev16,
     8,  // 8x2Reverse
     {{1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14}}},
    {"kArm64S128ZipLeft",
     kArm64S128ZipLeft,
     16,
     {{0, 1, 16, 17, 2, 3, 18, 19, 4, 5, 20, 21, 6, 7, 22, 23}}},
    {"kArm64S128ZipRight",
     kArm64S128ZipRight,
     16,
     {{8, 9, 24, 25, 10, 11, 26, 27, 12, 13, 28, 29, 14, 15, 30, 31}}},
    {"kArm64S128UnzipLeft",
     kArm64S128UnzipLeft,
     16,
     {{0, 1, 4, 5, 8, 9, 12, 13, 16, 17, 20, 21, 24, 25, 28, 29}}},
    {"kArm64S128UnzipRight",
     kArm64S128UnzipRight,
     16,
     {{2, 3, 6, 7, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 30, 31}}},
    {"kArm64S128TransposeLeft",
     kArm64S128TransposeLeft,
     16,
     {{0, 1, 16, 17, 4, 5, 20, 21, 8, 9, 24, 25, 12, 13, 28, 29}}},
    {"kArm64S128TransposeRight",
     kArm64S128TransposeRight,
     16,
     {{2, 3, 18, 19, 6, 7, 22, 23, 10, 11, 26, 27, 14, 15, 30, 31}}},
    {"kArm64I8x16Shuffle",
     kArm64I8x16Shuffle,
     0,
     {{0, 16, 0, 16, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23}}},
    {"kArm64S128ZipLeft",
     kArm64S128ZipLeft,
     8,
     {{0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23}}},
    {"kArm64S128ZipRight",
     kArm64S128ZipRight,
     8,
     {{8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31}}},
    {"kArm64S128UnzipLeft",
     kArm64S128UnzipLeft,
     8,
     {{0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30}}},
    {"kArm64S128UnzipRight",
     kArm64S128UnzipRight,
     8,
     {{1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31}}},
    {"kArm64S128TransposeLeft",
     kArm64S128TransposeLeft,
     8,
     {{0, 16, 2, 18, 4, 20, 6, 22, 8, 24, 10, 26, 12, 28, 14, 30}}},
    {"kArm64S128TransposeRight",
     kArm64S128TransposeRight,
     8,
     {{1, 17, 3, 19, 5, 21, 7, 23, 9, 25, 11, 27, 13, 29, 15, 31}}},
    {"kArm64S128Rev64",
     kArm64S128Rev64,
     32,  // 32x2Reverse
     {{4, 5, 6, 7, 0, 1, 2, 3, 12, 13, 14, 15, 8, 9, 10, 11}}},
    {"kArm64S128Rev64",
     kArm64S128Rev64,
     16,  // 16x4Reverse
     {{6, 7, 4, 5, 2, 3, 0, 1, 14, 15, 12, 13, 10, 11, 8, 9}}},
    {"kArm64S128Rev32",
     kArm64S128Rev32,
     16,  // 16x2Reverse
     {{2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13}}},
};

using TurboshaftInstructionSelectorS128ShuffleTest =
    TurboshaftInstructionSelectorTestWithParam<S128ShuffleInst>;

TEST_P(TurboshaftInstructionSelectorS128ShuffleTest, CanonicalTest) {
  const S128ShuffleInst inst = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder m(this, type, type, type, type);
  m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                            Simd128ShuffleOp::Kind::kI8x16,
                            inst.shuffle.data()));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
  if (inst.lane_size) {
    EXPECT_EQ(inst.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  }
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorS128ShuffleTest,
                         ::testing::ValuesIn(kShuffles));

// Two-input patterns that only select from one input.
const S128ShuffleInst kSwizzles[] = {
    {"kArm64S128ZipLeft",
     kArm64S128ZipLeft,
     8,
     {{0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7}}},
    {"kArm64S128ZipRight",
     kArm64S128ZipRight,
     16,
     {{8, 9, 8, 9, 10, 11, 10, 11, 12, 13, 12, 13, 14, 15, 14, 15}}},
    {"kArm64S128UnzipLeft",
     kArm64S128UnzipLeft,
     32,
     {{0, 1, 2, 3, 8, 9, 10, 11, 0, 1, 2, 3, 8, 9, 10, 11}}},
    {"kArm64S128UnzipRight",
     kArm64S128UnzipRight,
     8,
     {{1, 3, 5, 7, 9, 11, 13, 15, 1, 3, 5, 7, 9, 11, 13, 15}}},
    {"kArm64S128TransposeLeft",
     kArm64S128TransposeLeft,
     16,
     {{0, 1, 0, 1, 4, 5, 4, 5, 8, 9, 8, 9, 12, 13, 12, 13}}},
    {"kArm64S128TransposeRight",
     kArm64S128TransposeRight,
     32,
     {{4, 5, 6, 7, 4, 5, 6, 7, 12, 13, 14, 15, 12, 13, 14, 15}}},
};

using TurboshaftInstructionSelectorS128SwizzleTest =
    TurboshaftInstructionSelectorTestWithParam<S128ShuffleInst>;

TEST_P(TurboshaftInstructionSelectorS128SwizzleTest, CanonicalTest) {
  const S128ShuffleInst inst = GetParam();
  const MachineType type = MachineType::Simd128();
  // Either both inputs are the same, or only the second one is selected from.
  for (bool same_input : {true, false}) {
    std::array<uint8_t, kSimd128Size> shuffle = inst.shuffle;
    if (!same_input) {
      for (uint8_t& lane : shuffle) lane += kSimd128Size;
    }
    StreamBuilder m(this, type, type, type);
    OpIndex input = m.Parameter(same_input ? 0 : 1);
    m.Return(m.Simd128Shuffle(same_input ? input : m.Parameter(0), input,
                              Simd128ShuffleOp::Kind::kI8x16, shuffle.data()));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(inst.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorS128SwizzleTest,
                         ::testing::ValuesIn(kSwizzles));

TEST_F(TurboshaftInstructionSelectorTest, NarrowSwizzle) {
  const MachineType type = MachineType::Simd128();
  const struct {
    Simd128ShuffleOp::Kind kind;
    ArchOpcode arch_opcode;
    std::array<uint8_t, kSimd128HalfSize> shuffle;
  } kCases[] = {
      {Simd128ShuffleOp::Kind::kI8x8,
       kArm64S128ZipLeft,
       {{0, 0, 1, 1, 2, 2, 3, 3}}},
      {Simd128ShuffleOp::Kind::kI8x8,
       kArm64S128ZipRight,
       {{8, 8, 9, 9, 10, 10, 11, 11}}},
      {Simd128ShuffleOp::Kind::kI8x4, kArm64S128ZipLeft, {{0, 0, 1, 1}}},
  };
  for (const auto& test : kCases) {
    StreamBuilder m(this, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(0), test.kind,
                              test.shuffle.data()));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(test.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  }
}

namespace {

struct S128HalfShuffleInst {
  const char* constructor_name;
  ArchOpcode arch_opcode;
  int lane_size;
  const std::array<uint8_t, kSimd128HalfSize> shuffle;
};

std::ostream& operator<<(std::ostream& os, const S128HalfShuffleInst& inst) {
  return os << inst.constructor_name
            << (inst.lane_size > 0 ? "." + std::to_string(inst.lane_size) : "");
}

}  // namespace

const S128HalfShuffleInst kHalfShuffles[] = {
    {"kArm64S128Rev64_LowerHalf",
     kArm64S128Rev64,
     8,  // 64x2ReverseBytes
     {{7, 6, 5, 4, 3, 2, 1, 0}}},
    {"kArm64S128UnzipLeft_LowerHalf",
     kArm64S128UnzipLeft,
     32,
     {{0, 1, 2, 3, 8, 9, 10, 11}}},
    {"kArm64S128UnzipRight_LowerHalf",
     kArm64S128UnzipRight,
     32,
     {{4, 5, 6, 7, 12, 13, 14, 15}}},
    {"kArm64S128ZipLeft_LowerHalf",
     kArm64S128ZipLeft,
     32,
     {{0, 1, 2, 3, 16, 17, 18, 19}}},
    {"kArm64S128ZipRight_LowerHalf",
     kArm64S128ZipRight,
     32,
     {{8, 9, 10, 11, 24, 25, 26, 27}}},
    {"kArm64S128TransposeRight_LowerHalf",
     kArm64S128TransposeRight,
     32,
     {{4, 5, 6, 7, 20, 21, 22, 23}}},
    {"kArm64S128Rev32_LowerHalf",
     kArm64S128Rev32,
     8,  // 32x4ReverseBytes
     {{3, 2, 1, 0, 7, 6, 5, 4}}},
    {"kArm64S128Rev64_LowerHalf",
     kArm64S128Rev64,
     32,  // 32x2Reverse
     {{4, 5, 6, 7, 0, 1, 2, 3}}},
    {"kArm64S128LowUnzipLeft",
     kArm64S128LowUnzipLeft,
     16,
     {{0, 1, 4, 5, 16, 17, 20, 21}}},
    {"kArm64S128LowUnzipRight",
     kArm64S128LowUnzipRight,
     16,
     {{2, 3, 6, 7, 18, 19, 22, 23}}},
    {"kArm64S128UnzipLeft_LowerHalf",
     kArm64S128UnzipLeft,
     16,
     {{0, 1, 4, 5, 8, 9, 12, 13}}},
    {"kArm64S128UnzipRight_LowerHalf",
     kArm64S128UnzipRight,
     16,
     {{2, 3, 6, 7, 10, 11, 14, 15}}},
    {"kArm64S128ZipLeft_LowerHalf",
     kArm64S128ZipLeft,
     16,
     {{0, 1, 16, 17, 2, 3, 18, 19}}},
    {"kArm64S128ZipRight_LowerHalf",
     kArm64S128ZipRight,
     16,
     {{8, 9, 24, 25, 10, 11, 26, 27}}},
    {"kArm64S128LowZipRight",
     kArm64S128LowZipRight,
     16,
     {{4, 5, 20, 21, 6, 7, 22, 23}}},
    {"kArm64S128TransposeLeft_LowerHalf",
     kArm64S128TransposeLeft,
     16,
     {{0, 1, 16, 17, 4, 5, 20, 21}}},
    {"kArm64S128TransposeRight_LowerHalf",
     kArm64S128TransposeRight,
     16,
     {{2, 3, 18, 19, 6, 7, 22, 23}}},
    {"kArm64S128Rev16_LowerHalf",
     kArm64S128Rev16,
     8,  // 16x8ReverseBytes
     {{1, 0, 3, 2, 5, 4, 7, 6}}},
    {"kArm64S128Rev64_LowerHalf",
     kArm64S128Rev64,
     16,  // 16x4Reverse
     {{6, 7, 4, 5, 2, 3, 0, 1}}},
    {"kArm64S128Rev32_LowerHalf",
     kArm64S128Rev32,
     16,  // 16x2Reverse
     {{2, 3, 0, 1, 6, 7, 4, 5}}},
    {"kArm64S128LowUnzipLeft",
     kArm64S128LowUnzipLeft,
     8,
     {{0, 2, 4, 6, 16, 18, 20, 22}}},
    {"kArm64S128LowUnzipRight",
     kArm64S128LowUnzipRight,
     8,
     {{1, 3, 5, 7, 17, 19, 21, 23}}},
    {"kArm64S128UnzipLeft_LowerHalf",
     kArm64S128UnzipLeft,
     8,
     {{0, 2, 4, 6, 8, 10, 12, 14}}},
    {"kArm64S128UnzipRight_LowerHalf",
     kArm64S128UnzipRight,
     8,
     {{1, 3, 5, 7, 9, 11, 13, 15}}},
    {"kArm64S128ZipLeft_LowerHalf",
     kArm64S128ZipLeft,
     8,
     {{0, 16, 1, 17, 2, 18, 3, 19}}},
    {"kArm64S128ZipRight_LowerHalf",
     kArm64S128ZipRight,
     8,
     {{8, 24, 9, 25, 10, 26, 11, 27}}},
    {"kArm64S128LowZipRight",
     kArm64S128LowZipRight,
     8,
     {{4, 20, 5, 21, 6, 22, 7, 23}}},
    {"kArm64S128TransposeLeft_LowerHalf",
     kArm64S128TransposeLeft,
     8,
     {{0, 16, 2, 18, 4, 20, 6, 22}}},
    {"kArm64S128TransposeRight_LowerHalf",
     kArm64S128TransposeRight,
     8,
     {{1, 17, 3, 19, 5, 21, 7, 23}}},
};

using TurboshaftInstructionSelectorS128HalfShuffleTest =
    TurboshaftInstructionSelectorTestWithParam<S128HalfShuffleInst>;

TEST_P(TurboshaftInstructionSelectorS128HalfShuffleTest, CanonicalTest) {
  const S128HalfShuffleInst inst = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder m(this, type, type, type, type);
  m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                            Simd128ShuffleOp::Kind::kI8x8,
                            inst.shuffle.data()));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(inst.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorS128HalfShuffleTest,
                         ::testing::ValuesIn(kHalfShuffles));

namespace {

struct DupAndShuffleInst {
  const char* constructor_name;
  ArchOpcode arch_opcode;
  unsigned expected_num_insts;
  int expected_param_index;
  int lane_size;
  int index;
  bool is_swizzle;
  const std::array<uint8_t, kSimd128Size> shuffle;
};

std::ostream& operator<<(std::ostream& os, const DupAndShuffleInst& inst) {
  return os << inst.constructor_name;
}

const DupAndShuffleInst kDupAndShuffles[] = {
    {"Dup 0 and UnzipLeft",
     kArm64S128UnzipLeft,
     3,
     0,
     16,
     0,
     true,
     {{0, 1, 4, 5, 8, 9, 12, 13, 0, 1, 0, 1, 0, 1, 0, 1}}},
    {"Dup 1 and UnzipLeft",
     kArm64S128UnzipLeft,
     3,
     0,
     16,
     1,
     true,
     {{0, 1, 4, 5, 8, 9, 12, 13, 2, 3, 2, 3, 2, 3, 2, 3}}},
    {"Dup 0 and UnzipRight",
     kArm64S128UnzipRight,
     3,
     0,
     16,
     0,
     true,
     {{2, 3, 6, 7, 10, 11, 14, 15, 0, 1, 0, 1, 0, 1, 0, 1}}},
    {"Dup 5 and swizzle ZipLeft",
     kArm64S128ZipLeft,
     3,
     0,
     8,
     5,
     true,
     {{0, 0, 1, 1, 2, 2, 3, 3, 5, 5, 5, 5, 5, 5, 5, 5}}},
    {"Dup 8 and UnzipRight",
     kArm64S128UnzipRight,
     3,
     1,
     16,
     0,
     false,
     {{2, 3, 6, 7, 10, 11, 14, 15, 16, 17, 16, 17, 16, 17, 16, 17}}},
    {"Dup and Deinterleave Bytes Even, Even",
     kArm64I8x16Shuffle,
     1,
     0,
     8,
     0,
     false,
     {{0, 4, 8, 12, 16, 20, 24, 28, 0, 0, 0, 0, 0, 0, 0, 0}}},
    {"Dup and Deinterleave Bytes Odd, Even",
     kArm64I8x16Shuffle,
     1,
     0,
     8,
     0,
     false,
     {{1, 5, 9, 13, 17, 21, 25, 29, 0, 0, 0, 0, 0, 0, 0, 0}}},
    {"Dup and Deinterleave Bytes Even, Odd",
     kArm64I8x16Shuffle,
     1,
     0,
     8,
     0,
     false,
     {{2, 6, 10, 14, 18, 22, 26, 30, 0, 0, 0, 0, 0, 0, 0, 0}}},
    {"Dup and Deinterleave Bytes Odd, Odd",
     kArm64I8x16Shuffle,
     1,
     0,
     8,
     0,
     false,
     {{3, 7, 11, 15, 19, 23, 27, 31, 0, 0, 0, 0, 0, 0, 0, 0}}},
    {"Dup and Deinterleave Shorts Even, Even",
     kArm64I8x16Shuffle,
     1,
     0,
     16,
     0,
     false,
     {{0, 1, 8, 9, 16, 17, 24, 25, 0, 1, 0, 1, 0, 1, 0, 1}}},
    {"Dup and Deinterleave Shorts Odd, Even",
     kArm64I8x16Shuffle,
     1,
     0,
     16,
     0,
     false,
     {{2, 3, 10, 11, 18, 19, 26, 27, 0, 1, 0, 1, 0, 1, 0, 1}}},
    {"Dup and Deinterleave Shorts Even, Odd",
     kArm64I8x16Shuffle,
     1,
     0,
     16,
     0,
     false,
     {{4, 5, 12, 13, 20, 21, 28, 29, 0, 1, 0, 1, 0, 1, 0, 1}}},
    {"Dup and Deinterleave Shorts Odd, Odd",
     kArm64I8x16Shuffle,
     1,
     0,
     16,
     0,
     false,
     {{6, 7, 14, 15, 22, 23, 30, 31, 0, 1, 0, 1, 0, 1, 0, 1}}},
};

}  // namespace

using TurboshaftInstructionSelectorDupAndShuffleTest =
    TurboshaftInstructionSelectorTestWithParam<DupAndShuffleInst>;

TEST_P(TurboshaftInstructionSelectorDupAndShuffleTest, DupAndShuffle) {
  const DupAndShuffleInst inst = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder m(this, type, type, type, type);
  m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                            Simd128ShuffleOp::Kind::kI8x16,
                            inst.shuffle.data()));
  Stream s = m.Build();
  EXPECT_EQ(inst.expected_num_insts, s.size());

  if (inst.expected_num_insts == 3) {
    // The dup
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(inst.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)),
              s.ToVreg(m.Parameter(inst.expected_param_index)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), inst.index);

    // The shuffle
    EXPECT_EQ(inst.arch_opcode, s[1]->arch_opcode());
    EXPECT_EQ(inst.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(m.Parameter(0)));
    if (inst.is_swizzle) {
      EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    } else {
      EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    }

    // Copy the top half of the dup into the result register.
    EXPECT_EQ(kArm64S128MoveLane, s[2]->arch_opcode());
    EXPECT_EQ(1U, s[2]->OutputCount());
  } else {
    DCHECK_EQ(inst.expected_num_insts, 1);
    EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorDupAndShuffleTest,
                         ::testing::ValuesIn(kDupAndShuffles));

TEST_F(TurboshaftInstructionSelectorTest, ReverseShuffle32x4Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {12, 13, 14, 15, 8, 9, 10, 11,
                               4,  5,  6,  7,  0, 1, 2,  3};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64S128Rev64, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128Extract, s[1]->arch_opcode());
    EXPECT_EQ(1U, s[1]->OutputCount());
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(1)));
  }
  {
    const uint8_t shuffle[] = {28, 29, 30, 31, 24, 25, 26, 27,
                               20, 21, 22, 23, 16, 17, 18, 19};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64S128Rev64, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128Extract, s[1]->arch_opcode());
  }
  {
    const uint8_t shuffle[] = {12, 13, 14, 15, 8, 9, 10, 11};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));

    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64S128Rev64, s[0]->arch_opcode());

    EXPECT_EQ(kArm64S128Extract, s[1]->arch_opcode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle64x2Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        16, 17, 18, 19, 20, 21, 22, 23, 8, 9, 10, 11, 12, 13, 14, 15,
    };
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());

    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 0);
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(4U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 1);
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(3)), 1);
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, IdentityShuffles) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {0, 1, 2,  3,  4,  5,  6,  7,
                               8, 9, 10, 11, 12, 13, 14, 15};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(0U, s.size());
  }
  {
    const uint8_t shuffle[] = {0, 1, 2,  3,  4,  5,  6,  7,
                               8, 9, 10, 11, 12, 13, 14, 15};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(0U, s.size());
  }
  {
    const uint8_t shuffle[] = {16, 17, 18, 19, 20, 21, 22, 23,
                               24, 25, 26, 27, 28, 29, 30, 31};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(0U, s.size());
  }
  {
    const uint8_t shuffle[] = {16, 17, 18, 19, 20, 21, 22, 23,
                               24, 25, 26, 27, 28, 29, 30, 31};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(0U, s.size());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, UnzipShuffle64x2Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {0,  1,  2,  3,  4,  5,  6,  7,
                               16, 17, 18, 19, 20, 21, 22, 23};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128UnzipLeft, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {16, 17, 18, 19, 20, 21, 22, 23,
                               0,  1,  2,  3,  4,  5,  6,  7};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128UnzipLeft, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {8,  9,  10, 11, 12, 13, 14, 15,
                               24, 25, 26, 27, 28, 29, 30, 31};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128UnzipRight, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {24, 25, 26, 27, 28, 29, 30, 31,
                               8,  9,  10, 11, 12, 13, 14, 15};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128UnzipRight, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ReverseShuffle64x2Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {8, 9, 10, 11, 12, 13, 14, 15,
                               0, 1, 2,  3,  4,  5,  6,  7};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Extract, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(8, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {24, 25, 26, 27, 28, 29, 30, 31,
                               16, 17, 18, 19, 20, 21, 22, 23};
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Extract, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(8, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

namespace {

struct SIMDDupInst {
  const uint8_t shuffle[16];
  int8_t lane_size;
  int32_t lane_idx;
  int input_reg_idx;
};

std::ostream& operator<<(std::ostream& os, const SIMDDupInst& inst) {
  return os << "Dup { lane size: " << static_cast<int>(inst.lane_size)
            << ", lane index: " << inst.lane_idx
            << ", reg: " << inst.input_reg_idx << " }";
}

}  // namespace

const SIMDDupInst kSIMD128DupInstructions[] = {
    {
        {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7},
        64,
        0,
        0,
    },
    {
        {8, 9, 10, 11, 12, 13, 14, 15, 8, 9, 10, 11, 12, 13, 14, 15},
        64,
        1,
        0,
    },
    {
        {16, 17, 18, 19, 20, 21, 22, 23, 16, 17, 18, 19, 20, 21, 22, 23},
        64,
        0,
        1,
    },
    {
        {24, 25, 26, 27, 28, 29, 30, 31, 24, 25, 26, 27, 28, 29, 30, 31},
        64,
        1,
        1,
    },
    {
        {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3},
        32,
        0,
        0,
    },
    {
        {20, 21, 22, 23, 20, 21, 22, 23, 20, 21, 22, 23, 20, 21, 22, 23},
        32,
        1,
        1,
    },
    {
        {28, 29, 30, 31, 28, 29, 30, 31, 28, 29, 30, 31, 28, 29, 30, 31},
        32,
        3,
        1,
    },
    {
        {12, 13, 12, 13, 12, 13, 12, 13, 12, 13, 12, 13, 12, 13, 12, 13},
        16,
        6,
        0,
    },
    {
        {3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3},
        8,
        3,
        0,
    },
};

using TurboshaftInstructionSelectorSimdSIMD128DupTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDDupInst>;

TEST_P(TurboshaftInstructionSelectorSimdSIMD128DupTest, SimdS128Dup) {
  const SIMDDupInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, param.shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(param.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(param.lane_idx, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(param.input_reg_idx)),
              s.ToVreg(s[0]->InputAt(0)));
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSimdSIMD128DupTest,
                         ::testing::ValuesIn(kSIMD128DupInstructions));

TEST_F(TurboshaftInstructionSelectorTest, OneLaneSwizzle32x4Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {0, 1, 2, 3, 4,  5,  6,  7,
                               4, 5, 6, 7, 12, 13, 14, 15};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128MoveLane, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {16, 17, 18, 19, 20, 21, 22, 23,
                               24, 25, 26, 27, 16, 17, 18, 19};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128MoveLane, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        0, 1, 2, 3, 0, 1, 2, 3, 8, 9, 10, 11, 12, 13, 14, 15,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Simd128Shuffle(m.Parameter(1), m.Parameter(0),
                     Simd128ShuffleOp::Kind::kI8x16, shuffle);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64S128MoveReg, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle8x1Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        5,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x1, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(5, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        19,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x1, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(3, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle8x2Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        5,
        7,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x2, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());

    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 5);
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(4U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 7);
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(3)), 1);
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        16,
        20,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x2, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());

    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 0);
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(4U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 4);
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(3)), 1);
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        8,
        24,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x2, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());

    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 8);
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(4U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 8);
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(3)), 1);
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle8x4Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        5,
        7,
        8,
        4,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    ExpectS128Tbl1Sequence(s, 0, m.Parameter(0), 0x04080705, 0x04080705,
                           0x04080705, 0x04080705);
  }
  {
    const uint8_t shuffle[] = {
        16,
        19,
        22,
        25,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    ExpectS128Tbl1Sequence(s, 0, m.Parameter(1), 0x09060300, 0x09060300,
                           0x09060300, 0x09060300);
  }
  {
    const uint8_t shuffle[] = {
        0,
        8,
        16,
        24,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(0),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 0);
    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 8);
    EXPECT_EQ(kArm64S128MoveLane, s[2]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(0)), s.ToVreg(s[1]->Output()));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[2]->InputAt(2)), 8);
    EXPECT_EQ(1U, s[2]->OutputCount());
  }
}

namespace {

struct AddSubHighNarrowTruncateConfig {
  const char* name;
  TSBinop operation;
  int lane_size;
  TSBinop binop;
  TSBinop shift;
  ArchOpcode hn_opcode;
  ArchOpcode hn2_opcode;
};

std::ostream& operator<<(std::ostream& os,
                         const AddSubHighNarrowTruncateConfig& config) {
  return os << config.name;
}

const AddSubHighNarrowTruncateConfig kAddSubHighNarrowTruncateConfigs[] = {
    {"I16x8TruncateI32x4AddShrS", TSBinop::kI16x8TruncateI32x4, 32,
     TSBinop::kI32x4Add, TSBinop::kI32x4ShrS, kArm64Addhn, kArm64Addhn2},
    {"I16x8TruncateI32x4SubShrS", TSBinop::kI16x8TruncateI32x4, 32,
     TSBinop::kI32x4Sub, TSBinop::kI32x4ShrS, kArm64Subhn, kArm64Subhn2},
    {"I16x8TruncateI32x4AddShrU", TSBinop::kI16x8TruncateI32x4, 32,
     TSBinop::kI32x4Add, TSBinop::kI32x4ShrU, kArm64Addhn, kArm64Addhn2},
    {"I16x8TruncateI32x4SubShrU", TSBinop::kI16x8TruncateI32x4, 32,
     TSBinop::kI32x4Sub, TSBinop::kI32x4ShrU, kArm64Subhn, kArm64Subhn2},
    {"I8x16TruncateI16x8AddShrS", TSBinop::kI8x16TruncateI16x8, 16,
     TSBinop::kI16x8Add, TSBinop::kI16x8ShrS, kArm64Addhn, kArm64Addhn2},
    {"I8x16TruncateI16x8SubShrS", TSBinop::kI8x16TruncateI16x8, 16,
     TSBinop::kI16x8Sub, TSBinop::kI16x8ShrS, kArm64Subhn, kArm64Subhn2},
    {"I8x16TruncateI16x8AddShrU", TSBinop::kI8x16TruncateI16x8, 16,
     TSBinop::kI16x8Add, TSBinop::kI16x8ShrU, kArm64Addhn, kArm64Addhn2},
    {"I8x16TruncateI16x8SubShrU", TSBinop::kI8x16TruncateI16x8, 16,
     TSBinop::kI16x8Sub, TSBinop::kI16x8ShrU, kArm64Subhn, kArm64Subhn2},
};

}  // namespace

using TurboshaftInstructionSelectorAddSubHighNarrowTruncateTest =
    TurboshaftInstructionSelectorTestWithParam<AddSubHighNarrowTruncateConfig>;

TEST_P(TurboshaftInstructionSelectorAddSubHighNarrowTruncateTest,
       ShiftedAddSub) {
  // Input:
  //   Truncate(
  //       Shr{S,U}(Add/Sub(left_low, right_low), {8, 16}),
  //       Shr{S,U}(Add/Sub(left_high, right_high), {8, 16}))
  // Expected:
  //   low = ADDHN/SUBHN(left_low, right_low)
  //   ADDHN2/SUBHN2(low, left_high, right_high)
  const auto& param = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder m(this, type, type, type, type, type);
  OpIndex amount = m.Int32Constant(param.lane_size / 2);
  OpIndex low = m.Emit(param.binop, m.Parameter(0), m.Parameter(1));
  OpIndex high = m.Emit(param.binop, m.Parameter(2), m.Parameter(3));
  low = m.Emit(param.shift, low, amount);
  high = m.Emit(param.shift, high, amount);
  OpIndex result = m.Emit(param.operation, low, high);
  m.Return(result);
  Stream s = m.Build();

  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(param.hn_opcode, s[0]->arch_opcode());
  EXPECT_EQ(param.hn2_opcode, s[1]->arch_opcode());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(param.lane_size,
            LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  ASSERT_EQ(1U, s[1]->OutputCount());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(3U, s[1]->InputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[1]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(m.Parameter(3)), s.ToVreg(s[1]->InputAt(2)));
  EXPECT_TRUE(s.IsSameAsFirst(s[1]->Output()));
  EXPECT_EQ(s.ToVreg(result), s.ToVreg(s[1]->Output()));
}

TEST_P(TurboshaftInstructionSelectorAddSubHighNarrowTruncateTest,
       TruncateZeroUpperHalf) {
  // Input:
  //   Truncate(Shr{S,U}(Add/Sub(left, right), {8, 16}), zero)
  // Expected:
  //   ADDHN/SUBHN(left, right)
  const AddSubHighNarrowTruncateConfig& config = GetParam();
  const MachineType type = MachineType::Simd128();
  StreamBuilder builder(this, type, type, type);
  const OpIndex value =
      builder.Emit(config.binop, builder.Parameter(0), builder.Parameter(1));
  const OpIndex shifted = builder.Emit(
      config.shift, value, builder.Int32Constant(config.lane_size / 2));
  const V<Simd128> zero = builder.Simd128Constant(Simd128ConstantOp::kZero);
  const OpIndex result = builder.Emit(config.operation, shifted, zero);
  builder.Return(result);
  const Stream stream = builder.Build();

  ASSERT_EQ(1U, stream.size());
  EXPECT_EQ(config.hn_opcode, stream[0]->arch_opcode());
  EXPECT_EQ(config.lane_size,
            LaneSizeBits(LaneSizeField::decode(stream[0]->opcode())));
  ASSERT_EQ(2U, stream[0]->InputCount());
  ASSERT_EQ(1U, stream[0]->OutputCount());
  EXPECT_EQ(stream.ToVreg(builder.Parameter(0)),
            stream.ToVreg(stream[0]->InputAt(0)));
  EXPECT_EQ(stream.ToVreg(builder.Parameter(1)),
            stream.ToVreg(stream[0]->InputAt(1)));
  EXPECT_EQ(stream.ToVreg(result), stream.ToVreg(stream[0]->Output()));
}

INSTANTIATE_TEST_SUITE_P(
    TurboshaftInstructionSelectorTest,
    TurboshaftInstructionSelectorAddSubHighNarrowTruncateTest,
    ::testing::ValuesIn(kAddSubHighNarrowTruncateConfigs));

TEST_F(TurboshaftInstructionSelectorTest, Shuffle8x8Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        5, 7, 8, 4, 1, 6, 3, 0,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64I8x16Shuffle, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        16, 18, 17, 30, 31, 20, 23, 28,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64I8x16Shuffle, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle16x8TopBottomInterleave) {
  const MachineType type = MachineType::Simd128();
  const uint8_t shuffle[] = {0, 1, 8,  9,  2, 3, 10, 11,
                             4, 5, 12, 13, 6, 7, 14, 15};
  StreamBuilder m(this, type, type, type, type);
  m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                            Simd128ShuffleOp::Kind::kI8x16, shuffle));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64S128UnzipRight, s[0]->arch_opcode());
  EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kArm64S128ZipLeft, s[1]->arch_opcode());
  EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[0]->OutputAt(0)), s.ToVreg(s[1]->InputAt(1)));
  EXPECT_EQ(1U, s[1]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle16x1Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        6,
        7,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x2, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(3, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {16, 17};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x2, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle16x2Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        6,
        7,
        10,
        11,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
  }
  {
    const uint8_t shuffle[] = {
        16,
        17,
        20,
        21,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128LowUnzipLeft, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        14,
        15,
        22,
        23,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());

    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 7);
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(4U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 3);
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(3)), 1);
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle16x4Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        2, 3, 6, 7, 10, 11, 0, 1,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    ExpectS128Tbl1SequenceWith64BitMask(s, 0, m.Parameter(0),
                                        0x01000b0a07060302);
  }
  {
    const uint8_t shuffle[] = {
        16, 17, 20, 21, 30, 31, 28, 29,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    ExpectS128Tbl1SequenceWith64BitMask(s, 0, m.Parameter(1),
                                        0x0d0c0f0e05040100);
  }
  {
    const uint8_t shuffle[] = {0, 1, 14, 15, 22, 23, 26, 27};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(4U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 0);
    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 7);
    EXPECT_EQ(kArm64S128MoveLane, s[2]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(0)), s.ToVreg(s[1]->Output()));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[2]->InputAt(2)), 3);
    EXPECT_EQ(kArm64S128MoveLane, s[3]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[3]->opcode())));
    EXPECT_EQ(s.ToVreg(s[3]->InputAt(0)), s.ToVreg(s[2]->Output()));
    EXPECT_EQ(s.ToVreg(s[3]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[3]->InputAt(2)), 5);
    EXPECT_EQ(1U, s[3]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle32x1Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        4,
        5,
        6,
        7,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(1, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        12,
        13,
        14,
        15,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x4, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(3, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle32x2Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        16, 17, 18, 19, 12, 13, 14, 15,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());

    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 0);
    EXPECT_EQ(1U, s[0]->OutputCount());

    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(4U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 3);
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(3)), 1);
    EXPECT_EQ(1U, s[1]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle32x4) {
  const MachineType type = MachineType::Simd128();
  {
    // shuffle32x4
    std::array<uint8_t, kSimd128Size> shuffle = {
        0, 1, 2, 3, 16, 17, 18, 19, 16, 17, 18, 19, 20, 21, 22, 23};
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x16, shuffle.data()));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[0]->InputAt(1)), 0);
    EXPECT_EQ(kArm64S128MoveLane, s[1]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(0)), s.ToVreg(s[0]->Output()));
    EXPECT_EQ(s.ToVreg(s[1]->InputAt(1)), s.ToVreg(m.Parameter(0)));
    EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 0);
    EXPECT_EQ(kArm64S128MoveLane, s[2]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[2]->opcode())));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(0)), s.ToVreg(s[1]->Output()));
    EXPECT_EQ(s.ToVreg(s[2]->InputAt(1)), s.ToVreg(m.Parameter(1)));
    EXPECT_EQ(s.ToInt32(s[2]->InputAt(2)), 1);
    EXPECT_EQ(1U, s[2]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Shuffle64x1Test) {
  const MachineType type = MachineType::Simd128();
  {
    const uint8_t shuffle[] = {
        8, 9, 10, 11, 12, 13, 14, 15,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128UnzipRight, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    const uint8_t shuffle[] = {
        24, 25, 26, 27, 28, 29, 30, 31,
    };
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128UnzipRight, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

namespace {

struct SIMDLowDupInst {
  const uint8_t shuffle[8];
  int8_t lane_size;
  int32_t lane_idx;
  int input_reg_idx;
};

std::ostream& operator<<(std::ostream& os, const SIMDLowDupInst& inst) {
  return os << "LowDup { lane size: " << static_cast<int>(inst.lane_size)
            << ", lane index: " << inst.lane_idx
            << ", reg: " << inst.input_reg_idx << " }";
}

}  // namespace

const SIMDLowDupInst kSIMDS128LowDupInstructions[] = {
    {
        {0, 1, 2, 3, 0, 1, 2, 3},
        32,
        0,
        0,
    },
    {
        {2, 3, 2, 3, 2, 3, 2, 3},
        16,
        1,
        0,
    },
    {
        {8, 9, 10, 11, 8, 9, 10, 11},
        32,
        2,
        0,
    },
    {
        {20, 21, 22, 23, 20, 21, 22, 23},
        32,
        1,
        1,
    },
    {
        {22, 22, 22, 22, 22, 22, 22, 22},
        8,
        6,
        1,
    },
    {
        {30, 31, 30, 31, 30, 31, 30, 31},
        16,
        7,
        1,
    }};

using TurboshaftInstructionSelectorSimdS128LowDupTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDLowDupInst>;

TEST_P(TurboshaftInstructionSelectorSimdS128LowDupTest, SimdS128LowDup) {
  const SIMDLowDupInst param = GetParam();
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128Shuffle(m.Parameter(0), m.Parameter(1),
                              Simd128ShuffleOp::Kind::kI8x8, param.shuffle));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128Dup, s[0]->arch_opcode());
    EXPECT_EQ(param.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(param.lane_idx, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(param.input_reg_idx)),
              s.ToVreg(s[0]->InputAt(0)));
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSimdS128LowDupTest,
                         ::testing::ValuesIn(kSIMDS128LowDupInstructions));

TEST_F(TurboshaftInstructionSelectorTest, MoveLane) {
  struct MoveLaneConfig {
    Simd128MoveLaneOp::Kind kind;
    uint8_t into_lane;
    uint8_t from_lane;
    int32_t lane_size;
  };

  std::array configs = std::to_array<MoveLaneConfig>({
      {Simd128MoveLaneOp::Kind::kI8x16, 11, 8, 8},
      {Simd128MoveLaneOp::Kind::kI16x8, 5, 7, 16},
      {Simd128MoveLaneOp::Kind::kI32x4, 3, 2, 32},
      {Simd128MoveLaneOp::Kind::kI64x2, 1, 0, 64},
      {Simd128MoveLaneOp::Kind::kF32x4, 2, 0, 32},
      {Simd128MoveLaneOp::Kind::kF64x2, 0, 1, 64},
  });

  const MachineType type = MachineType::Simd128();
  for (const auto& config : configs) {
    StreamBuilder m(this, type, type, type);
    m.Return(m.Simd128MoveLane(m.Parameter(0), m.Parameter(1), config.kind,
                               config.into_lane, config.from_lane));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64S128MoveLane, s[0]->arch_opcode());
    EXPECT_EQ(config.lane_size,
              LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(config.from_lane, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(config.into_lane, s.ToInt32(s[0]->InputAt(3)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, MoveLaneZero) {
  struct MoveLaneConfig {
    Simd128MoveLaneOp::Kind kind;
    unsigned expected_size;
    InstructionCode expected_opcode;
  };
  std::array configs = std::to_array<MoveLaneConfig>({
      {Simd128MoveLaneOp::Kind::kI32x4, 1, kArm64Float32Move},
      {Simd128MoveLaneOp::Kind::kI64x2, 1, kArm64Float64Move},
      {Simd128MoveLaneOp::Kind::kF32x4, 1, kArm64Float32Move},
      {Simd128MoveLaneOp::Kind::kF64x2, 1, kArm64Float64Move},
      {Simd128MoveLaneOp::Kind::kI8x16, 2, kArm64S128MoveLane},
      {Simd128MoveLaneOp::Kind::kI16x8, 2, kArm64S128MoveLane},
  });

  const MachineType type = MachineType::Simd128();
  for (const auto& config : configs) {
    StreamBuilder m(this, type, type);
    uint8_t data[kSimd128Size] = {0};
    OpIndex zero = m.Simd128Constant(data);
    m.Return(m.Simd128MoveLane(zero, m.Parameter(0), config.kind, 0, 0));
    Stream s = m.Build();
    ASSERT_EQ(config.expected_size, s.size());
    if (s.size() == 1U) {
      EXPECT_EQ(config.expected_opcode, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    } else {
      EXPECT_EQ(config.expected_opcode, s[1]->arch_opcode());
      EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(1)));
    }
  }
}

using TurboshaftInstructionSelectorSimdStoreLaneTest =
    TurboshaftInstructionSelectorTestWithParam<
        std::tuple<int, ArchOpcode, std::array<int32_t, 20>>>;

TEST_P(TurboshaftInstructionSelectorSimdStoreLaneTest, LaneZeroRegisterIndex) {
  int lane_size_in_bytes = std::get<0>(GetParam());
  StreamBuilder builder(this, MachineType::Int32(), MachineType::Pointer(),
                        MachineType::Pointer(), MachineType::Simd128());
  builder.Simd128LaneMemory(
      builder.Parameter(0), builder.Parameter(1), builder.Parameter(2),
      Simd128LaneMemoryOp::Mode::kStore, LoadOp::Kind::Trapping(),
      Simd128LaneMemoryOp::LaneKindFromBytes(lane_size_in_bytes), 0, 0);
  builder.Return(builder.Int32Constant(0));
  Stream stream = builder.Build();
  ASSERT_EQ(2U, stream.size());
  EXPECT_EQ(kArm64Add, stream[0]->arch_opcode());
  EXPECT_EQ(kArm64StoreLane, stream[1]->arch_opcode());
  EXPECT_EQ(0, stream.ToInt32(stream[1]->InputAt(1)));
}

TEST_P(TurboshaftInstructionSelectorSimdStoreLaneTest, LaneZeroImmediateIndex) {
  const auto& [lane_size_in_bytes, store_opcode, immediates] = GetParam();
  for (int32_t index : immediates) {
    StreamBuilder builder(this, MachineType::Int32(), MachineType::Pointer(),
                          MachineType::Simd128());
    builder.Simd128LaneMemory(
        builder.Parameter(0), builder.Int64Constant(index),
        builder.Parameter(1), Simd128LaneMemoryOp::Mode::kStore,
        LoadOp::Kind::Trapping(),
        Simd128LaneMemoryOp::LaneKindFromBytes(lane_size_in_bytes), 0, 0);
    builder.Return(builder.Int32Constant(0));
    Stream stream = builder.Build();
    ASSERT_EQ(1U, stream.size());
    EXPECT_EQ(store_opcode, stream[0]->arch_opcode());
    EXPECT_EQ(kMode_MRI, stream[0]->addressing_mode());
    EXPECT_EQ(index, stream.ToInt32(stream[0]->InputAt(2)));
  }
}

INSTANTIATE_TEST_SUITE_P(
    TurboshaftInstructionSelectorTest,
    TurboshaftInstructionSelectorSimdStoreLaneTest,
    ::testing::Values(std::make_tuple(1, kArm64StrVb, kLoadStoreImmediates8),
                      std::make_tuple(2, kArm64StrVh, kLoadStoreImmediates16),
                      std::make_tuple(4, kArm64StrVs, kLoadStoreImmediates32),
                      std::make_tuple(8, kArm64StrVd, kLoadStoreImmediates64)));

TEST_F(TurboshaftInstructionSelectorTest, LoadTwoMultiple) {
  {
    // Test deinterleaved 64x4 protected load, register index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer(),
                    MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Parameter(1), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k64x4);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kI64x2Add));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 64x4 protected load, immediate index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Int64Constant(8), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k64x4);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kI64x2Add));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(8, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 32x8 protected load, register index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer(),
                    MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Parameter(1), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k32x8);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kI32x4Mul));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 32x8 protected load, immediate index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Int64Constant(4), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k32x8);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kI32x4Sub));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(4, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 16x16 protected load, register index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer(),
                    MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Parameter(1), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k16x16);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kS128Or));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 16x16 protected load, immediate index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Int64Constant(2), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k16x16);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kS128Xor));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(2, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 8x32 protected load, register index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer(),
                    MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Parameter(1), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k8x32);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kS128Or));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
  {
    // Test deinterleaved 8x32 protected load, immediate index.
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer());
    OpIndex load = m.Simd128LoadPairDeinterleave(
        m.Parameter(0), m.Int64Constant(16), LoadOp::Kind::Trapping(),
        Simd128LoadPairDeinterleaveOp::Kind::k8x32);
    m.Return(m.Simd128Binop(m.Projection(load, 0), m.Projection(load, 1),
                            Simd128BinopOp::Kind::kS128Xor));
    Stream s = m.Build();
    ASSERT_EQ(3U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(16, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kArm64S128LoadPairDeinterleave, s[1]->arch_opcode());
    EXPECT_TRUE(s[1]->InputAt(1)->IsImmediate());
    EXPECT_EQ(0, s.ToInt32(s[1]->InputAt(1)));
    EXPECT_EQ(2U, s[1]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Sha3Test) {
  const MachineType type = MachineType::Simd128();
  {
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.S128Xor(m.Parameter(0),
                       m.S128AndNot(m.Parameter(1), m.Parameter(2))));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Bcax, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    } else {
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(kArm64S128AndNot, s[0]->arch_opcode());
      EXPECT_EQ(kArm64S128Xor, s[1]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
  {
    StreamBuilder m(this, type, type, type, type);
    m.Return(m.S128Xor(m.S128AndNot(m.Parameter(0), m.Parameter(1)),
                       m.Parameter(2)));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      EXPECT_EQ(kArm64Bcax, s[0]->arch_opcode());
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    } else {
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(kArm64S128AndNot, s[0]->arch_opcode());
      EXPECT_EQ(kArm64S128Xor, s[1]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[1]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
  {
    StreamBuilder m(this, type, type, type, type);
    m.Return(
        m.S128Xor(m.Parameter(0), m.S128Xor(m.Parameter(1), m.Parameter(2))));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      EXPECT_EQ(kArm64Eor3, s[0]->arch_opcode());
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    } else {
      EXPECT_EQ(kArm64S128Xor, s[0]->arch_opcode());
      EXPECT_EQ(kArm64S128Xor, s[1]->arch_opcode());
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
  {
    StreamBuilder m(this, type, type, type, type);
    m.Return(
        m.S128Xor(m.S128Xor(m.Parameter(0), m.Parameter(1)), m.Parameter(2)));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      EXPECT_EQ(kArm64Eor3, s[0]->arch_opcode());
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    } else {
      EXPECT_EQ(kArm64S128Xor, s[0]->arch_opcode());
      EXPECT_EQ(kArm64S128Xor, s[1]->arch_opcode());
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[1]->InputAt(1)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex x = m.S128Xor(m.Parameter(0), m.Parameter(1));
    m.Return(m.S128Or(m.I64x2Shl(x, m.Int32Constant(32)),
                      m.I64x2ShrU(x, m.Int32Constant(32))));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Xar, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToInt32(s[0]->InputAt(2)), 32);
    } else {
      ASSERT_EQ(4U, s.size());
    }
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex x = m.S128Xor(m.Parameter(0), m.Parameter(1));
    m.Return(m.S128Or(m.I64x2ShrU(x, m.Int32Constant(24)),
                      m.I64x2Shl(x, m.Int32Constant(40))));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Xar, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToInt32(s[0]->InputAt(2)), 24);
    } else {
      ASSERT_EQ(4U, s.size());
    }
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex x = m.S128Xor(m.Parameter(0), m.Parameter(1));
    m.Return(m.S128Or(m.I64x2Shl(x, m.Int32Constant(1)),
                      m.I64x2ShrU(x, m.Int32Constant(63))));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Xar, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToInt32(s[0]->InputAt(2)), 63);
    } else {
      ASSERT_EQ(4U, s.size());
    }
  }
  {
    StreamBuilder m(this, type, type, type);
    OpIndex x = m.S128And(m.Parameter(0), m.Parameter(1));
    m.Return(m.S128Or(m.I64x2Shl(x, m.Int32Constant(1)),
                      m.I64x2ShrU(x, m.Int32Constant(63))));
    Stream s = m.Build();
    if (CpuFeatures::IsSupported(SHA3)) {
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(kArm64S128And, s[0]->arch_opcode());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(kArm64Xar, s[1]->arch_opcode());
      EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
      EXPECT_EQ(s.ToInt32(s[1]->InputAt(1)), 0);
      EXPECT_EQ(s.ToInt32(s[1]->InputAt(2)), 63);
    } else {
      ASSERT_EQ(4U, s.size());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, MemoryCopy) {
  if (CpuFeatures::IsSupported(MOPS)) {
    const MachineType type = MachineType::Uint64();
    StreamBuilder m(this, MachineType::Int32(), type, type, type);
    m.MemoryCopy(m.Parameter(0), m.Parameter(1), m.Parameter(2));
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cpy, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(2)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, MemoryFill) {
  if (CpuFeatures::IsSupported(MOPS)) {
    const MachineType ptr_type = MachineType::Uint64();
    StreamBuilder m(this, MachineType::Int32(), ptr_type, MachineType::Int32(),
                    ptr_type);
    m.MemoryFill(m.Parameter(0), m.Parameter(1), m.Parameter(2));
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Set, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(2)));
  }
}

#endif  // V8_ENABLE_WEBASSEMBLY

TEST_F(TurboshaftInstructionSelectorTest, Word32MulWithImmediate) {
  // x * (2^k + 1) -> x + (x << k)
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Mul(m.Parameter(0), m.Int32Constant((1 << k) + 1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // (2^k + 1) * x -> x + (x << k)
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Mul(m.Int32Constant((1 << k) + 1), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // x * (2^k + 1) + c -> x + (x << k) + c
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(
        m.Word32Add(m.Word32Mul(m.Parameter(0), m.Int32Constant((1 << k) + 1)),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add32, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // (2^k + 1) * x + c -> x + (x << k) + c
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(
        m.Word32Add(m.Word32Mul(m.Int32Constant((1 << k) + 1), m.Parameter(0)),
                    m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add32, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c + x * (2^k + 1) -> c + x + (x << k)
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(m.Word32Add(
        m.Parameter(0),
        m.Word32Mul(m.Parameter(1), m.Int32Constant((1 << k) + 1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add32, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c + (2^k + 1) * x -> c + x + (x << k)
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(m.Word32Add(
        m.Parameter(0),
        m.Word32Mul(m.Int32Constant((1 << k) + 1), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add32, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c - x * (2^k + 1) -> c - x + (x << k)
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(m.Word32Sub(
        m.Parameter(0),
        m.Word32Mul(m.Parameter(1), m.Int32Constant((1 << k) + 1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Sub32, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c - (2^k + 1) * x -> c - x + (x << k)
  TRACED_FORRANGE(int32_t, k, 1, 30) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    m.Return(m.Word32Sub(
        m.Parameter(0),
        m.Word32Mul(m.Int32Constant((1 << k) + 1), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Sub32, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64MulWithImmediate) {
  // x * (2^k + 1) -> x + (x << k)
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(
        m.Word64Mul(m.Parameter(0), m.Int64Constant((int64_t{1} << k) + 1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // (2^k + 1) * x -> x + (x << k)
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(
        m.Word64Mul(m.Int64Constant((int64_t{1} << k) + 1), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // x * (2^k + 1) + c -> x + (x << k) + c
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Add(
        m.Word64Mul(m.Parameter(0), m.Int64Constant((int64_t{1} << k) + 1)),
        m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // (2^k + 1) * x + c -> x + (x << k) + c
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Add(
        m.Word64Mul(m.Int64Constant((int64_t{1} << k) + 1), m.Parameter(0)),
        m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c + x * (2^k + 1) -> c + x + (x << k)
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Add(
        m.Parameter(0),
        m.Word64Mul(m.Parameter(1), m.Int64Constant((int64_t{1} << k) + 1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c + (2^k + 1) * x -> c + x + (x << k)
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Add(
        m.Parameter(0),
        m.Word64Mul(m.Int64Constant((int64_t{1} << k) + 1), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c - x * (2^k + 1) -> c - x + (x << k)
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Sub(
        m.Parameter(0),
        m.Word64Mul(m.Parameter(1), m.Int64Constant((int64_t{1} << k) + 1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Sub, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // c - (2^k + 1) * x -> c - x + (x << k)
  TRACED_FORRANGE(int64_t, k, 1, 62) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    m.Return(m.Word64Sub(
        m.Parameter(0),
        m.Word64Mul(m.Int64Constant((int64_t{1} << k) + 1), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Sub, s[1]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(k, s.ToInt64(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

// -----------------------------------------------------------------------------
// Floating point instructions.

using TurboshaftInstructionSelectorFPArithTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorFPArithTest, Parameter) {
  const MachInst2 fpa = GetParam();
  StreamBuilder m(this, fpa.machine_type, fpa.machine_type, fpa.machine_type);
  m.Return(m.Emit(fpa.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(fpa.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorFPArithTest,
                         ::testing::ValuesIn(kFPArithInstructions));

using TurboshaftInstructionSelectorFPCmpTest =
    TurboshaftInstructionSelectorTestWithParam<FPCmp>;

TEST_P(TurboshaftInstructionSelectorFPCmpTest, Parameter) {
  const FPCmp cmp = GetParam();
  StreamBuilder m(this, MachineType::Int32(), cmp.mi.machine_type,
                  cmp.mi.machine_type);
  m.Return(m.Emit(cmp.mi.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(cmp.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_set, s[0]->flags_mode());
  EXPECT_EQ(cmp.cond, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorFPCmpTest, WithImmediateZeroOnRight) {
  const FPCmp cmp = GetParam();
  StreamBuilder m(this, MachineType::Int32(), cmp.mi.machine_type);
  if (cmp.mi.machine_type == MachineType::Float64()) {
    m.Return(m.Emit(cmp.mi.op, m.Parameter(0), m.Float64Constant(0.0)));
  } else {
    m.Return(m.Emit(cmp.mi.op, m.Parameter(0), m.Float32Constant(0.0f)));
  }
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(cmp.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_set, s[0]->flags_mode());
  EXPECT_EQ(cmp.cond, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorFPCmpTest, WithImmediateZeroOnLeft) {
  const FPCmp cmp = GetParam();
  StreamBuilder m(this, MachineType::Int32(), cmp.mi.machine_type);
  if (cmp.mi.machine_type == MachineType::Float64()) {
    m.Return(m.Emit(cmp.mi.op, m.Float64Constant(0.0), m.Parameter(0)));
  } else {
    m.Return(m.Emit(cmp.mi.op, m.Float32Constant(0.0f), m.Parameter(0)));
  }
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(cmp.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_set, s[0]->flags_mode());
  EXPECT_EQ(cmp.commuted_cond, s[0]->flags_condition());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorFPCmpTest,
                         ::testing::ValuesIn(kFPCmpInstructions));

TEST_F(TurboshaftInstructionSelectorTest, Float32SelectWithRegisters) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32(),
                  MachineType::Float32());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Float32CMove(cond, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Float32SelectWithZero) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Float32CMove(cond, m.Parameter(0), m.Float32Constant(0.0f)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_TRUE(s[0]->InputAt(3)->IsImmediate());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Float64SelectWithRegisters) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64(),
                  MachineType::Float64());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Float64CMove(cond, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Float64SelectWithZero) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Float64CMove(cond, m.Parameter(0), m.Float64Constant(0.0f)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_TRUE(s[0]->InputAt(3)->IsImmediate());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Word32SelectWithRegisters) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                  MachineType::Int32());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Word32CMove(cond, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Word32SelectWithZero) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Word32CMove(cond, m.Parameter(0), m.Int32Constant(0)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_TRUE(s[0]->InputAt(3)->IsImmediate());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Word32SelectOnTstWithImmediate) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                  MachineType::Int32(), MachineType::Int32());
  // The constant cannot be encoded as an immediate of a compare.
  const int32_t kPowerOfTwo = 1 << 24;
  OpIndex cond = m.Uint32LessThan(m.Parameter(0), m.Int32Constant(kPowerOfTwo));
  m.Return(m.Word32CMove(cond, m.Parameter(1), m.Parameter(2)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  ASSERT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(~(kPowerOfTwo - 1), s.ToInt32(s[0]->InputAt(1)));
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Word32SelectIsZeroExtended) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Int32(),
                  MachineType::Int32());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.ChangeUint32ToUint64(
      m.Word32CMove(cond, m.Parameter(0), m.Parameter(1))));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64SelectWithRegisters) {
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                  MachineType::Int64());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Word64CMove(cond, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64SelectWithZero) {
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
  OpIndex cond = m.Int32Constant(1);
  m.Return(m.Word64CMove(cond, m.Parameter(0), m.Int64Constant(0)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
  EXPECT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_TRUE(s[0]->InputAt(3)->IsImmediate());
  EXPECT_EQ(kFlags_select, s[0]->flags_mode());
  EXPECT_EQ(kNotEqual, s[0]->flags_condition());
}

// -----------------------------------------------------------------------------
// Conversions.

using TurboshaftInstructionSelectorConversionTest =
    TurboshaftInstructionSelectorTestWithParam<Conversion>;

TEST_P(TurboshaftInstructionSelectorConversionTest, Parameter) {
  const Conversion conv = GetParam();
  StreamBuilder m(this, conv.mi.machine_type, conv.src_machine_type);
  m.Return(m.Emit(conv.mi.op, m.Parameter(0)));
  Stream s = m.Build();
  if (conv.mi.arch_opcode == kArchNop) {
    ASSERT_EQ(0U, s.size());
    return;
  }
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(conv.mi.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorConversionTest,
                         ::testing::ValuesIn(kConversionInstructions));

using TurboshaftInstructionSelectorElidedChangeUint32ToUint64Test =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorElidedChangeUint32ToUint64Test, Parameter) {
  const MachInst2 binop = GetParam();
  StreamBuilder m(this, MachineType::Uint64(), binop.machine_type,
                  binop.machine_type);
  m.Return(
      m.ChangeUint32ToUint64(m.Emit(binop.op, m.Parameter(0), m.Parameter(1))));
  Stream s = m.Build();
  // Make sure the `ChangeUint32ToUint64` node turned into a no-op.
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(binop.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(
    TurboshaftInstructionSelectorTest,
    TurboshaftInstructionSelectorElidedChangeUint32ToUint64Test,
    ::testing::ValuesIn(kCanElideChangeUint32ToUint64));

using TurboshaftInstructionSelectorElidedChangeUint32ToUint64MultiOutputTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorElidedChangeUint32ToUint64MultiOutputTest,
       Parameter) {
  const MachInst2 binop = GetParam();
  StreamBuilder m(this, MachineType::Uint64(), binop.machine_type,
                  binop.machine_type);
  m.Return(m.ChangeUint32ToUint64(
      m.Projection(m.Emit(binop.op, m.Parameter(0), m.Parameter(1)), 0)));
  Stream s = m.Build();
  // Make sure the `ChangeUint32ToUint64` node turned into a no-op.
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(binop.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(
    TurboshaftInstructionSelectorTest,
    TurboshaftInstructionSelectorElidedChangeUint32ToUint64MultiOutputTest,
    ::testing::ValuesIn(kCanElideChangeUint32ToUint64MultiOutput));

TEST_F(TurboshaftInstructionSelectorTest, ChangeUint32ToUint64AfterLoad) {
  // For each case, make sure the `ChangeUint32ToUint64` node turned into a
  // no-op.

  // Ldrb
  {
    StreamBuilder m(this, MachineType::Uint64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeUint32ToUint64(
        m.Load(MachineType::Uint8(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrb, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // Ldrh
  {
    StreamBuilder m(this, MachineType::Uint64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeUint32ToUint64(
        m.Load(MachineType::Uint16(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrh, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // LdrW
  {
    StreamBuilder m(this, MachineType::Uint64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeUint32ToUint64(
        m.Load(MachineType::Uint32(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64LdrW, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ChangeInt32ToInt64AfterLoad) {
  // For each case, test that the conversion is merged into the load
  // operation.
  // ChangeInt32ToInt64(Load_Uint8) -> Ldrb
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeInt32ToInt64(
        m.Load(MachineType::Uint8(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrb, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // ChangeInt32ToInt64(Load_Int8) -> Ldrsb
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeInt32ToInt64(
        m.Load(MachineType::Int8(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrsb, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // ChangeInt32ToInt64(Load_Uint16) -> Ldrh
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeInt32ToInt64(
        m.Load(MachineType::Uint16(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrh, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // ChangeInt32ToInt64(Load_Int16) -> Ldrsh
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeInt32ToInt64(
        m.Load(MachineType::Int16(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrsh, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // ChangeInt32ToInt64(Load_Uint32) -> Ldrsw
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeInt32ToInt64(
        m.Load(MachineType::Uint32(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrsw, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // ChangeInt32ToInt64(Load_Int32) -> Ldrsw
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                    MachineType::Pointer());
    m.Return(m.ChangeInt32ToInt64(
        m.Load(MachineType::Int32(), m.Parameter(0), m.Parameter(1))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldrsw, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ChangeInt32ToInt64WithWord32Sar) {
  // Test the mod 32 behaviour of Word32ShiftRightArithmetic by iterating up
  // to 33.
  TRACED_FORRANGE(int32_t, imm, 0, 33) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32());
    m.Return(m.ChangeInt32ToInt64(
        m.Word32ShiftRightArithmetic(m.Parameter(0), m.Int32Constant(imm))));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sbfx, s[0]->arch_opcode());
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(imm & 0x1f, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(32 - (imm & 0x1f), s.ToInt32(s[0]->InputAt(2)));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64SarWithChangeInt32ToInt64) {
  TRACED_FORRANGE(int32_t, imm, -31, 63) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int32());
    m.Return(m.Word64ShiftRightArithmetic(m.ChangeInt32ToInt64(m.Parameter(0)),
                                          m.Int32Constant(imm)));
    Stream s = m.Build();
    // Optimization should only be applied when 0 <= imm < 32
    if (0 <= imm && imm < 32) {
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Sbfx, s[0]->arch_opcode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
      EXPECT_EQ(32 - imm, s.ToInt64(s[0]->InputAt(2)));
    } else {
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(kArm64Sxtw, s[0]->arch_opcode());
      EXPECT_EQ(1U, s[0]->InputCount());
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(kArm64Asr, s[1]->arch_opcode());
      EXPECT_EQ(2U, s[1]->InputCount());
      EXPECT_EQ(1U, s[1]->OutputCount());
      EXPECT_EQ(imm, s.ToInt64(s[1]->InputAt(1)));
    }
  }
}

// -----------------------------------------------------------------------------
// Memory access instructions.

namespace {

struct MemoryAccess {
  MemoryRepresentation memory_rep;
  RegisterRepresentation result_rep;
  ArchOpcode ldr_opcode;
  ArchOpcode str_opcode;
  std::array<int32_t, 20> immediates;
};

std::ostream& operator<<(std::ostream& os, const MemoryAccess& memacc) {
  return os << memacc.memory_rep << ":" << memacc.result_rep;
}

}  // namespace

// clang-format off
static const MemoryAccess kMemoryAccesses[] = {
    {MemoryRepresentation::Int8(),
     RegisterRepresentation::Word32(),
     kArm64LdrsbW,
     kArm64Strb,
     kLoadStoreImmediates8},
    {MemoryRepresentation::Uint8(),
     RegisterRepresentation::Word32(),
     kArm64Ldrb,
     kArm64Strb,
     kLoadStoreImmediates8},
    {MemoryRepresentation::Int16(),
     RegisterRepresentation::Word32(),
     kArm64LdrshW,
     kArm64Strh,
     kLoadStoreImmediates16},
    {MemoryRepresentation::Uint16(),
     RegisterRepresentation::Word32(),
     kArm64Ldrh,
     kArm64Strh,
     kLoadStoreImmediates16},
    {MemoryRepresentation::Int32(),
     RegisterRepresentation::Word32(),
     kArm64LdrW,
     kArm64StrW,
     kLoadStoreImmediates32},
    {MemoryRepresentation::Uint32(),
     RegisterRepresentation::Word32(),
     kArm64LdrW,
     kArm64StrW,
     kLoadStoreImmediates32},
    {MemoryRepresentation::Int64(),
     RegisterRepresentation::Word64(),
     kArm64Ldr,
     kArm64Str,
     kLoadStoreImmediates64},
    {MemoryRepresentation::Uint64(),
     RegisterRepresentation::Word64(),
     kArm64Ldr,
     kArm64Str,
     kLoadStoreImmediates64},
    {MemoryRepresentation::Float32(),
     RegisterRepresentation::Float32(),
     kArm64LdrVs,
     kArm64StrVs,
     kLoadStoreImmediates32},
    {MemoryRepresentation::Float64(),
     RegisterRepresentation::Float64(),
     kArm64LdrVd,
     kArm64StrVd,
     kLoadStoreImmediates64},
#if V8_ENABLE_WEBASSEMBLY
    {MemoryRepresentation::Simd128(),
     RegisterRepresentation::Simd128(),
     kArm64LdrVq,
     kArm64StrVq,
     {-256, -255, -3,   -2,   -1,   0,     1,     2,     3,     255,
      256,  272,  4096, 8192, 8208, 16384, 16400, 32752, 65504, 65520}},
#endif  // V8_ENABLE_WEBASSEMBLY
    {MemoryRepresentation::SandboxedPointer(),
     RegisterRepresentation::Word64(),
     kArm64LdrDecodeSandboxedPointer,
     kArm64StrEncodeSandboxedPointer,
     kLoadStoreImmediates64},
};

static const MemoryAccess kMemoryAccessesTagged[] = {
#ifdef V8_COMPRESS_POINTERS
    {MemoryRepresentation::AnyTagged(),
     RegisterRepresentation::Compressed(),
     kArm64LdrW,
     kArm64StrCompressTagged,
     kLoadStoreImmediates32},
    {MemoryRepresentation::TaggedPointer(),
     RegisterRepresentation::Compressed(),
     kArm64LdrW,
     kArm64StrCompressTagged,
     kLoadStoreImmediates32},
    {MemoryRepresentation::TaggedSigned(),
     RegisterRepresentation::Compressed(),
     kArm64LdrW,
     kArm64StrCompressTagged,
     kLoadStoreImmediates32},
    {MemoryRepresentation::AnyTagged(),
     RegisterRepresentation::Tagged(),
     kArm64LdrDecompressTagged,
     kArm64StrCompressTagged,
     kLoadStoreImmediates32},
    {MemoryRepresentation::TaggedPointer(),
     RegisterRepresentation::Tagged(),
     kArm64LdrDecompressTagged,
     kArm64StrCompressTagged,
     kLoadStoreImmediates32},
    {MemoryRepresentation::TaggedSigned(),
     RegisterRepresentation::Tagged(),
     kArm64LdrDecompressTaggedSigned,
     kArm64StrCompressTagged,
     kLoadStoreImmediates32},
#else
    {MemoryRepresentation::AnyTagged(),
     RegisterRepresentation::Compressed(),
     kArm64Ldr,
     kArm64StrCompressTagged,
     kLoadStoreImmediates64},
    {MemoryRepresentation::TaggedPointer(),
     RegisterRepresentation::Compressed(),
     kArm64Ldr,
     kArm64StrCompressTagged,
     kLoadStoreImmediates64},
    {MemoryRepresentation::TaggedSigned(),
     RegisterRepresentation::Compressed(),
     kArm64Ldr,
     kArm64StrCompressTagged,
     kLoadStoreImmediates64},
    {MemoryRepresentation::AnyTagged(),
     RegisterRepresentation::Tagged(),
     kArm64Ldr,
     kArm64StrCompressTagged,
     kLoadStoreImmediates64},
    {MemoryRepresentation::TaggedPointer(),
     RegisterRepresentation::Tagged(),
     kArm64Ldr,
     kArm64StrCompressTagged,
     kLoadStoreImmediates64},
    {MemoryRepresentation::TaggedSigned(),
     RegisterRepresentation::Tagged(),
     kArm64Ldr,
     kArm64StrCompressTagged,
     kLoadStoreImmediates64},
#endif  // V8_COMPRESS_POINTERS
    {MemoryRepresentation::AnyUncompressedTagged(),
     RegisterRepresentation::Tagged(),
     kArm64Ldr,
     kArm64Str,
     kLoadStoreImmediates64},
    {MemoryRepresentation::UncompressedTaggedPointer(),
     RegisterRepresentation::Tagged(),
     kArm64Ldr,
     kArm64Str,
     kLoadStoreImmediates64},
    {MemoryRepresentation::UncompressedTaggedSigned(),
     RegisterRepresentation::Tagged(),
     kArm64Ldr,
     kArm64Str,
     kLoadStoreImmediates64},
};
// clang-format on

using TurboshaftInstructionSelectorMemoryAccessTest =
    TurboshaftInstructionSelectorTestWithParam<MemoryAccess>;

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, LoadWithParameters) {
  const MemoryAccess memacc = GetParam();
  StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                  MachineType::Pointer(), MachineType::Int64());
  m.Return(m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0),
                  m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(memacc.ldr_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, LoadWithImmediateIndex) {
  const MemoryAccess memacc = GetParam();
  TRACED_FOREACH(int32_t, index, memacc.immediates) {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer());
    m.Return(m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0),
                    m.Int64Constant(index)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(memacc.ldr_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(kMode_MRI, s[0]->addressing_mode());
    ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(index, s.ToInt32(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

#ifdef V8_ENABLE_SANDBOX
TEST_F(TurboshaftInstructionSelectorTest,
       LoadProtectedPointerWithImmediateIndex) {
  TRACED_FOREACH(int32_t, index, kLoadStoreImmediates32) {
    StreamBuilder m(this, MachineType::ProtectedPointer(),
                    MachineType::Pointer());
    m.Return(m.Load(MemoryRepresentation::ProtectedPointer(),
                    RegisterRepresentation::Tagged(), m.Parameter(0),
                    m.Int64Constant(index)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64LdrDecompressProtected, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(kMode_MRI, s[0]->addressing_mode());
    ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(index, s.ToInt32(s[0]->InputAt(1)));
  }
  // Offsets not encodable as a 32-bit load immediate use a register.
  const int32_t kNonImmediates[] = {-257, 257, 16384};
  TRACED_FOREACH(int32_t, index, kNonImmediates) {
    StreamBuilder m(this, MachineType::ProtectedPointer(),
                    MachineType::Pointer());
    m.Return(m.Load(MemoryRepresentation::ProtectedPointer(),
                    RegisterRepresentation::Tagged(), m.Parameter(0),
                    m.Int64Constant(index)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64LdrDecompressProtected, s[0]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    EXPECT_EQ(2U, s[0]->InputCount());
  }
}
#endif  // V8_ENABLE_SANDBOX

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, StoreWithParameters) {
  const MemoryAccess memacc = GetParam();
  StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                  MachineType::Int64(), memacc.memory_rep.ToMachineType());
  m.Store(memacc.memory_rep, m.Parameter(0), m.Parameter(1), m.Parameter(2),
          kNoWriteBarrier);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(memacc.str_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
  EXPECT_EQ(3U, s[0]->InputCount());
  EXPECT_EQ(0U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, StoreWithImmediateIndex) {
  const MemoryAccess memacc = GetParam();
  TRACED_FOREACH(int32_t, index, memacc.immediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                    memacc.memory_rep.ToMachineType());
    m.Store(memacc.memory_rep, m.Parameter(0), m.Int64Constant(index),
            m.Parameter(1), kNoWriteBarrier);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(memacc.str_opcode, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(kMode_MRI, s[0]->addressing_mode());
    ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(2)->kind());
    EXPECT_EQ(index, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(0U, s[0]->OutputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, StoreZero) {
  const MemoryAccess memacc = GetParam();
  TRACED_FOREACH(int32_t, index, memacc.immediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer());
    MachineRepresentation rep =
        memacc.memory_rep.ToMachineType().representation();
    OpIndex zero;
    switch (rep) {
      case MachineRepresentation::kWord8:
      case MachineRepresentation::kWord16:
      case MachineRepresentation::kWord32:
        zero = m.Word32Constant(0);
        break;
      case MachineRepresentation::kWord64:
      case MachineRepresentation::kSandboxedPointer:
        zero = m.Int64Constant(0);
        break;
      case MachineRepresentation::kFloat32:
        zero = m.Float32Constant(0);
        break;
      case MachineRepresentation::kFloat64:
        zero = m.Float64Constant(0);
        break;
#if V8_ENABLE_WEBASSEMBLY
      case MachineRepresentation::kSimd128: {
        uint8_t data[kSimd128Size] = {0};
        zero = m.Simd128Constant(data);
        break;
      }
#endif  // V8_ENABLE_WEBASSEMBLY
      // A tagged pointer cannot be zero.
      case MachineRepresentation::kTaggedPointer:
        continue;
      // TODO(arm64): Match Smi(0) with the zero register.
      case MachineRepresentation::kTagged:
      case MachineRepresentation::kTaggedSigned:
        continue;
      default:
        UNREACHABLE();
    }
    m.Store(memacc.memory_rep, m.Parameter(0), m.Int64Constant(index), zero,
            kNoWriteBarrier);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    if (rep == MachineRepresentation::kSimd128) {
#if V8_ENABLE_WEBASSEMBLY
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(memacc.str_opcode, s[1]->arch_opcode());
      EXPECT_EQ(kMode_MRI, s[1]->addressing_mode());
      ASSERT_EQ(3U, s[1]->InputCount());
      ASSERT_EQ(InstructionOperand::IMMEDIATE, s[1]->InputAt(2)->kind());
      EXPECT_EQ(index, s.ToInt32(s[1]->InputAt(2)));
      EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
      EXPECT_EQ(1U, s[0]->OutputCount());
      ASSERT_EQ(s.ToVreg(s[0]->OutputAt(0)), s.ToVreg(s[1]->InputAt(0)));
      for (size_t i = 0; i < s[0]->InputCount(); i++) {
        EXPECT_EQ(0, s.ToInt64(s[0]->InputAt(i)));
      }
      EXPECT_EQ(0U, s[1]->OutputCount());
#endif  // V8_ENABLE_WEBASSEMBLY
    } else {
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(memacc.str_opcode, s[0]->arch_opcode());
      EXPECT_EQ(kMode_MRI, s[0]->addressing_mode());
      ASSERT_EQ(3U, s[0]->InputCount());
      ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(2)->kind());
      EXPECT_EQ(index, s.ToInt32(s[0]->InputAt(2)));
      ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(0)->kind());
      switch (rep) {
        case MachineRepresentation::kWord8:
        case MachineRepresentation::kWord16:
        case MachineRepresentation::kWord32:
        case MachineRepresentation::kWord64:
        case MachineRepresentation::kSandboxedPointer:
          EXPECT_EQ(0, s.ToInt64(s[0]->InputAt(0)));
          break;
        case MachineRepresentation::kFloat32:
          EXPECT_EQ(0, s.ToFloat32(s[0]->InputAt(0)));
          break;
        case MachineRepresentation::kFloat64:
          EXPECT_EQ(0, s.ToFloat64(s[0]->InputAt(0)));
          break;
        default:
          UNREACHABLE();
      }
      EXPECT_EQ(0U, s[0]->OutputCount());
    }
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, LoadWithShiftedIndex) {
  const MemoryAccess memacc = GetParam();
  TRACED_FORRANGE(int, immediate_shift, 0, 4) {
    // 32 bit shift
    {
      StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                      MachineType::Pointer(), MachineType::Int32());
      OpIndex const index =
          m.Word32ShiftLeft(m.Parameter(1), m.Int32Constant(immediate_shift));
      m.Return(m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0),
                      m.ChangeUint32ToUint64(index)));
      Stream s = m.Build();
      if (memacc.memory_rep == MemoryRepresentation::Simd128()) {
        ASSERT_EQ(2U, s.size());
        EXPECT_EQ(memacc.ldr_opcode, s[1]->arch_opcode());
        EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
      } else {
        // Make sure we haven't merged the shift into the load instruction.
        ASSERT_NE(1U, s.size());
        EXPECT_NE(memacc.ldr_opcode, s[0]->arch_opcode());
        EXPECT_NE(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
      }
    }
    // 64 bit shift
    {
      StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                      MachineType::Pointer(), MachineType::Int64());
      OpIndex const index =
          m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(immediate_shift));
      m.Return(
          m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
      Stream s = m.Build();
      if (immediate_shift == memacc.memory_rep.SizeInBytesLog2()) {
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(memacc.ldr_opcode, s[0]->arch_opcode());
        EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
        EXPECT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(1U, s[0]->OutputCount());
      } else if (memacc.memory_rep == MemoryRepresentation::Simd128()) {
        // Make sure we haven't merged the shift into the load instruction.
        ASSERT_EQ(2U, s.size());
        EXPECT_EQ(memacc.ldr_opcode, s[1]->arch_opcode());
        EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
      } else {
        // Make sure we haven't merged the shift into the load instruction.
        ASSERT_NE(1U, s.size());
        EXPECT_NE(memacc.ldr_opcode, s[0]->arch_opcode());
        EXPECT_NE(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
      }
    }
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest, StoreWithShiftedIndex) {
  const MemoryAccess memacc = GetParam();
  TRACED_FORRANGE(int, immediate_shift, 0, 4) {
    // 32 bit shift
    {
      StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                      MachineType::Int32(), memacc.memory_rep.ToMachineType());
      OpIndex const index =
          m.Word32ShiftLeft(m.Parameter(1), m.Int32Constant(immediate_shift));
      m.Store(memacc.memory_rep, m.Parameter(0), m.ChangeUint32ToUint64(index),
              m.Parameter(2), kNoWriteBarrier);
      m.Return(m.Int32Constant(0));
      Stream s = m.Build();
      if (memacc.memory_rep == MemoryRepresentation::Simd128()) {
        ASSERT_EQ(2U, s.size());
        EXPECT_EQ(memacc.str_opcode, s[1]->arch_opcode());
        EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
      } else {
        // Make sure we haven't merged the shift into the store instruction.
        ASSERT_NE(1U, s.size());
        EXPECT_NE(memacc.str_opcode, s[0]->arch_opcode());
        EXPECT_NE(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
      }
    }
    // 64 bit shift
    {
      StreamBuilder m(this, MachineType::Int64(), MachineType::Pointer(),
                      MachineType::Int64(), memacc.memory_rep.ToMachineType());
      OpIndex const index =
          m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(immediate_shift));
      m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
              kNoWriteBarrier);
      m.Return(m.Int64Constant(0));
      Stream s = m.Build();
      if (immediate_shift == memacc.memory_rep.SizeInBytesLog2()) {
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(memacc.str_opcode, s[0]->arch_opcode());
        EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
        EXPECT_EQ(4U, s[0]->InputCount());
        EXPECT_EQ(0U, s[0]->OutputCount());
      } else if (memacc.memory_rep == MemoryRepresentation::Simd128()) {
        ASSERT_EQ(2U, s.size());
        EXPECT_EQ(memacc.str_opcode, s[1]->arch_opcode());
        EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
      } else {
        // Make sure we haven't merged the shift into the store instruction.
        ASSERT_NE(1U, s.size());
        EXPECT_NE(memacc.str_opcode, s[0]->arch_opcode());
        EXPECT_NE(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
      }
    }
  }
}

namespace {

// Offsets c in (x << k) + c that fit an add or sub immediate.
const int64_t kScaledIndexOffsets[] = {
    -0xfff000, -4096, -4095, -7, -1, 0, 1, 7, 4095, 4096, 0xfff000};

// Offsets c in (x << k) + c that don't.
const int64_t kScaledIndexNonImmediateOffsets[] = {
    std::numeric_limits<int64_t>::min(), -4097, 4097, 0x123456,
    int64_t{1} << 32};

}  // namespace

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       LoadWithShiftedIndexAndOffset) {
  const MemoryAccess memacc = GetParam();
  const int shift = memacc.memory_rep.SizeInBytesLog2();
  for (bool zero_extend : {false, true}) {
    SCOPED_TRACE(zero_extend ? "uxtw" : "lsl");
    const AddressingMode mode =
        zero_extend ? kMode_Operand2_R_UXTW_I : kMode_Operand2_R_LSL_I;
    // [base, x, lsl #k] or [base, w, uxtw #k]
    {
      StreamBuilder m(
          this, memacc.memory_rep.ToMachineType(), MachineType::Pointer(),
          zero_extend ? MachineType::Uint32() : MachineType::Int64());
      OpIndex x =
          zero_extend ? m.ChangeUint32ToUint64(m.Parameter(1)) : m.Parameter(1);
      OpIndex index = m.Word64ShiftLeft(x, m.Int32Constant(shift));
      m.Return(
          m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(memacc.ldr_opcode, s[0]->arch_opcode());
      EXPECT_EQ(mode, s[0]->addressing_mode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
    }
    // add/sub tmp, base, #|c|; [tmp, x, lsl #k] or [tmp, w, uxtw #k]
    TRACED_FOREACH(int64_t, offset, kScaledIndexOffsets) {
      StreamBuilder m(
          this, memacc.memory_rep.ToMachineType(), MachineType::Pointer(),
          zero_extend ? MachineType::Uint32() : MachineType::Int64());
      OpIndex x =
          zero_extend ? m.ChangeUint32ToUint64(m.Parameter(1)) : m.Parameter(1);
      OpIndex index = m.Word64Add(m.Word64ShiftLeft(x, m.Int32Constant(shift)),
                                  m.Int64Constant(offset));
      m.Return(
          m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
      Stream s = m.Build();
      const Instruction* load = s[s.size() - 1];
      if (offset == 0) {
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(load->InputAt(0)));
      } else {
        ASSERT_EQ(2U, s.size());
        EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
        ASSERT_EQ(2U, s[0]->InputCount());
        EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
        EXPECT_EQ(offset, s.ToInt64(s[0]->InputAt(1)));
        ASSERT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(load->InputAt(0)));
      }
      EXPECT_EQ(memacc.ldr_opcode, load->arch_opcode());
      EXPECT_EQ(mode, load->addressing_mode());
      ASSERT_EQ(3U, load->InputCount());
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(load->InputAt(1)));
      EXPECT_EQ(shift, s.ToInt32(load->InputAt(2)));
      EXPECT_EQ(1U, load->OutputCount());
    }
  }
  // An offset that is not an immediate stays in the index.
  TRACED_FOREACH(int64_t, offset, kScaledIndexNonImmediateOffsets) {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Int64());
    OpIndex index =
        m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                    m.Int64Constant(offset));
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(memacc.ldr_opcode, s[1]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
    ASSERT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(1)));
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       StoreWithShiftedIndexAndOffset) {
  const MemoryAccess memacc = GetParam();
  const int shift = memacc.memory_rep.SizeInBytesLog2();
  for (bool zero_extend : {false, true}) {
    SCOPED_TRACE(zero_extend ? "uxtw" : "lsl");
    const AddressingMode mode =
        zero_extend ? kMode_Operand2_R_UXTW_I : kMode_Operand2_R_LSL_I;
    // [base, x, lsl #k] or [base, w, uxtw #k]
    {
      StreamBuilder m(
          this, MachineType::Int32(), MachineType::Pointer(),
          zero_extend ? MachineType::Uint32() : MachineType::Int64(),
          memacc.memory_rep.ToMachineType());
      OpIndex x =
          zero_extend ? m.ChangeUint32ToUint64(m.Parameter(1)) : m.Parameter(1);
      OpIndex index = m.Word64ShiftLeft(x, m.Int32Constant(shift));
      m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
              kNoWriteBarrier);
      m.Return(m.Int32Constant(0));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(memacc.str_opcode, s[0]->arch_opcode());
      EXPECT_EQ(mode, s[0]->addressing_mode());
      ASSERT_EQ(4U, s[0]->InputCount());
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(2)));
      EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(3)));
      EXPECT_EQ(0U, s[0]->OutputCount());
    }
    // add/sub tmp, base, #|c|; [tmp, x, lsl #k] or [tmp, w, uxtw #k]
    TRACED_FOREACH(int64_t, offset, kScaledIndexOffsets) {
      StreamBuilder m(
          this, MachineType::Int32(), MachineType::Pointer(),
          zero_extend ? MachineType::Uint32() : MachineType::Int64(),
          memacc.memory_rep.ToMachineType());
      OpIndex x =
          zero_extend ? m.ChangeUint32ToUint64(m.Parameter(1)) : m.Parameter(1);
      OpIndex index = m.Word64Add(m.Word64ShiftLeft(x, m.Int32Constant(shift)),
                                  m.Int64Constant(offset));
      m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
              kNoWriteBarrier);
      m.Return(m.Int32Constant(0));
      Stream s = m.Build();
      const Instruction* store = s[s.size() - 1];
      if (offset == 0) {
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(store->InputAt(1)));
      } else {
        ASSERT_EQ(2U, s.size());
        EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
        ASSERT_EQ(2U, s[0]->InputCount());
        EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
        EXPECT_EQ(offset, s.ToInt64(s[0]->InputAt(1)));
        ASSERT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(store->InputAt(1)));
      }
      EXPECT_EQ(memacc.str_opcode, store->arch_opcode());
      EXPECT_EQ(mode, store->addressing_mode());
      ASSERT_EQ(4U, store->InputCount());
      EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(store->InputAt(0)));
      EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(store->InputAt(2)));
      EXPECT_EQ(shift, s.ToInt32(store->InputAt(3)));
      EXPECT_EQ(0U, store->OutputCount());
    }
  }
  // An offset that is not an immediate stays in the index.
  TRACED_FOREACH(int64_t, offset, kScaledIndexNonImmediateOffsets) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                    MachineType::Int64(), memacc.memory_rep.ToMachineType());
    OpIndex index =
        m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                    m.Int64Constant(offset));
    m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
            kNoWriteBarrier);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(memacc.str_opcode, s[1]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
    ASSERT_EQ(3U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[1]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(2)));
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       LoadWithZeroExtendedIndex) {
  const MemoryAccess memacc = GetParam();
  // [base, w, uxtw]
  {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Uint32());
    OpIndex index = m.ChangeUint32ToUint64(m.Parameter(1));
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(memacc.ldr_opcode, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTW_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // A 32-bit add is already zero-extended: [base, x]
  {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Uint32());
    OpIndex index =
        m.ChangeUint32ToUint64(m.Word32Add(m.Parameter(1), m.Parameter(1)));
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    EXPECT_EQ(memacc.ldr_opcode, s[1]->arch_opcode());
    EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
    ASSERT_EQ(2U, s[1]->InputCount());
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       StoreWithZeroExtendedIndex) {
  const MemoryAccess memacc = GetParam();
  // [base, w, uxtw]
  StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                  MachineType::Uint32(), memacc.memory_rep.ToMachineType());
  OpIndex index = m.ChangeUint32ToUint64(m.Parameter(1));
  m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
          kNoWriteBarrier);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(memacc.str_opcode, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_UXTW_I, s[0]->addressing_mode());
  ASSERT_EQ(4U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(2)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(2)));
  EXPECT_EQ(0, s.ToInt32(s[0]->InputAt(3)));
  EXPECT_EQ(0U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       ShiftedIndexWithOtherUses) {
  const MemoryAccess memacc = GetParam();
  const int shift = memacc.memory_rep.SizeInBytesLog2();
  // The shift is also stored. The access still scales x itself.
  {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Int64());
    OpIndex shifted = m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift));
    m.Store(MemoryRepresentation::Uint64(), m.Parameter(0), m.Int64Constant(0),
            shifted, kNoWriteBarrier);
    OpIndex index = m.Word64Add(shifted, m.Int64Constant(8));
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    ASSERT_EQ(4U, s.size());
    EXPECT_EQ(kArm64Lsl, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add, s[2]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[2]->InputAt(0)));
    EXPECT_EQ(8, s.ToInt64(s[2]->InputAt(1)));
    EXPECT_EQ(memacc.ldr_opcode, s[3]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[3]->addressing_mode());
    ASSERT_EQ(3U, s[3]->InputCount());
    EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[3]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[3]->InputAt(1)));
    EXPECT_EQ(shift, s.ToInt32(s[3]->InputAt(2)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                    MachineType::Int64(), memacc.memory_rep.ToMachineType());
    OpIndex shifted = m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift));
    m.Store(MemoryRepresentation::Uint64(), m.Parameter(0), m.Int64Constant(0),
            shifted, kNoWriteBarrier);
    OpIndex index = m.Word64Add(shifted, m.Int64Constant(8));
    m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
            kNoWriteBarrier);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(4U, s.size());
    EXPECT_EQ(kArm64Lsl, s[0]->arch_opcode());
    EXPECT_EQ(kArm64Add, s[2]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[2]->InputAt(0)));
    EXPECT_EQ(memacc.str_opcode, s[3]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[3]->addressing_mode());
    ASSERT_EQ(4U, s[3]->InputCount());
    EXPECT_EQ(s.ToVreg(s[2]->Output()), s.ToVreg(s[3]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[3]->InputAt(2)));
    EXPECT_EQ(shift, s.ToInt32(s[3]->InputAt(3)));
  }
  // The add is also stored, so it stays the index.
  {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Int64());
    OpIndex index =
        m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                    m.Int64Constant(8));
    m.Store(MemoryRepresentation::Uint64(), m.Parameter(0), m.Int64Constant(0),
            index, kNoWriteBarrier);
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    const Instruction* load = s[s.size() - 1];
    EXPECT_EQ(memacc.ldr_opcode, load->arch_opcode());
    EXPECT_EQ(kMode_MRR, load->addressing_mode());
    ASSERT_EQ(2U, load->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(load->InputAt(0)));
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       OtherShiftedIndexAndOffset) {
  const MemoryAccess memacc = GetParam();
  // A shift that is not the scale of the access. Offset 8 is a load/store
  // immediate for every access size.
  const int shift = memacc.memory_rep.SizeInBytesLog2() + 1;
  // add tmp, base, x, lsl #k; [tmp, #8]
  {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Int64());
    OpIndex index =
        m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                    m.Int64Constant(8));
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(memacc.ldr_opcode, s[1]->arch_opcode());
    EXPECT_EQ(kMode_MRI, s[1]->addressing_mode());
    ASSERT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ(8, s.ToInt32(s[1]->InputAt(1)));
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                    MachineType::Int64(), memacc.memory_rep.ToMachineType());
    OpIndex index =
        m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                    m.Int64Constant(8));
    m.Store(memacc.memory_rep, m.Parameter(0), index, m.Parameter(2),
            kNoWriteBarrier);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(memacc.str_opcode, s[1]->arch_opcode());
    EXPECT_EQ(kMode_MRI, s[1]->addressing_mode());
    ASSERT_EQ(3U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(1)));
    EXPECT_EQ(8, s.ToInt32(s[1]->InputAt(2)));
  }
  // An offset that is a sub immediate but not a load/store immediate stays in
  // the index.
  {
    StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                    MachineType::Pointer(), MachineType::Int64());
    OpIndex index =
        m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                    m.Int64Constant(-300));
    m.Return(
        m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
    Stream s = m.Build();
    const Instruction* load = s[s.size() - 1];
    EXPECT_EQ(memacc.ldr_opcode, load->arch_opcode());
    EXPECT_EQ(kMode_MRR, load->addressing_mode());
  }
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       ScaledIndexAndLoadStoreOnlyOffset) {
  const MemoryAccess memacc = GetParam();
  const int shift = memacc.memory_rep.SizeInBytesLog2();
  // Every one-byte load/store immediate is also an add or sub immediate.
  if (shift == 0) return;
  // A scaled load/store immediate that is not an add or sub immediate.
  const int offset = 4096 + (1 << shift);
  // add tmp, base, x, lsl #k; [tmp, #c]
  StreamBuilder m(this, memacc.memory_rep.ToMachineType(),
                  MachineType::Pointer(), MachineType::Int64());
  OpIndex index =
      m.Word64Add(m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift)),
                  m.Int64Constant(offset));
  m.Return(m.Load(memacc.memory_rep, memacc.result_rep, m.Parameter(0), index));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
  ASSERT_EQ(3U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
  EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(2)));
  EXPECT_EQ(memacc.ldr_opcode, s[1]->arch_opcode());
  EXPECT_EQ(kMode_MRI, s[1]->addressing_mode());
  ASSERT_EQ(2U, s[1]->InputCount());
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(offset, s.ToInt32(s[1]->InputAt(1)));
}

TEST_P(TurboshaftInstructionSelectorMemoryAccessTest,
       SharedShiftedIndexWithOffsets) {
  const MemoryAccess memacc = GetParam();
  const int shift = memacc.memory_rep.SizeInBytesLog2();
  // Two accesses share x << k. Both scale x themselves, so no shift is left:
  //   add tmp, base, #c; [tmp, x, lsl #k]
  StreamBuilder m(this, MachineType::Int32(), MachineType::Pointer(),
                  MachineType::Int64(), memacc.memory_rep.ToMachineType());
  OpIndex shifted = m.Word64ShiftLeft(m.Parameter(1), m.Int32Constant(shift));
  const int offsets[] = {16, 32};
  for (int offset : offsets) {
    m.Store(memacc.memory_rep, m.Parameter(0),
            m.Word64Add(shifted, m.Int64Constant(offset)), m.Parameter(2),
            kNoWriteBarrier);
  }
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(4U, s.size());
  for (int i = 0; i < 2; i++) {
    SCOPED_TRACE(i);
    const Instruction* add = s[2 * i];
    const Instruction* store = s[2 * i + 1];
    EXPECT_EQ(kArm64Add, add->arch_opcode());
    EXPECT_EQ(kMode_None, add->addressing_mode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(add->InputAt(0)));
    EXPECT_EQ(offsets[i], s.ToInt32(add->InputAt(1)));
    EXPECT_EQ(memacc.str_opcode, store->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_LSL_I, store->addressing_mode());
    ASSERT_EQ(4U, store->InputCount());
    EXPECT_EQ(s.ToVreg(add->Output()), s.ToVreg(store->InputAt(1)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(store->InputAt(2)));
    EXPECT_EQ(shift, s.ToInt32(store->InputAt(3)));
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorMemoryAccessTest,
                         ::testing::ValuesIn(kMemoryAccesses));
INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTestTagged,
                         TurboshaftInstructionSelectorMemoryAccessTest,
                         ::testing::ValuesIn(kMemoryAccessesTagged));

#if V8_ENABLE_WEBASSEMBLY
TEST_F(TurboshaftInstructionSelectorTest, LoadTransform) {
  using test_config =
      std::tuple<Simd128LoadTransformOp::TransformKind, ArchOpcode, int>;
  std::array configs = std::to_array<test_config>({
      {Simd128LoadTransformOp::TransformKind::k8x8S, kArm64Sxtl, 16},
      {Simd128LoadTransformOp::TransformKind::k8x8U, kArm64Uxtl, 16},
      {Simd128LoadTransformOp::TransformKind::k16x4S, kArm64Sxtl, 32},
      {Simd128LoadTransformOp::TransformKind::k16x4U, kArm64Uxtl, 32},
      {Simd128LoadTransformOp::TransformKind::k32x2S, kArm64Sxtl, 64},
      {Simd128LoadTransformOp::TransformKind::k32x2U, kArm64Uxtl, 64},
  });

  for (const auto& config : configs) {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Pointer(),
                    MachineType::Pointer());
    OpIndex base = m.Parameter(0);
    OpIndex index = m.Parameter(1);
    Simd128LoadTransformOp::TransformKind transform_kind = std::get<0>(config);
    LoadOp::Kind load_kind = LoadOp::Kind::Trapping();
    m.Return(m.Simd128LoadTransform(base, index, load_kind, transform_kind, 8));
    Stream s = m.Build();

    ArchOpcode expected_opcode = std::get<1>(config);
    int expected_lanesize = std::get<2>(config);

    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64LdrVd, s[0]->arch_opcode());
    EXPECT_EQ(expected_opcode, s[1]->arch_opcode());
    EXPECT_EQ(expected_lanesize,
              LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
  }
}
#endif  // V8_ENABLE_WEBASSEMBLY

// This list doesn't contain kTrustedPointerWriteBarrier because only trusted
// pointer fields can be stored to with that barrier kind.
static const WriteBarrierKind kWriteBarrierKinds[] = {
    kMapWriteBarrier, kPointerWriteBarrier, kEphemeronKeyWriteBarrier,
    kFullWriteBarrier};

const int32_t kStoreWithBarrierImmediates[] = {
    -256, -255, -3,   -2,   -1,   0,    1,     2,     3,     255,
    256,  264,  4096, 4104, 8192, 8200, 16384, 16392, 32752, 32760};

using TurboshaftInstructionSelectorStoreWithBarrierTest =
    TurboshaftInstructionSelectorTestWithParam<WriteBarrierKind>;

TEST_P(TurboshaftInstructionSelectorStoreWithBarrierTest,
       StoreWithWriteBarrierParameters) {
  const WriteBarrierKind barrier_kind = GetParam();
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                  MachineType::Int64(), MachineType::AnyTagged());
  m.Store(MachineRepresentation::kTagged, m.Parameter(0), m.Parameter(1),
          m.Parameter(2), barrier_kind);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build(kAllExceptNopInstructions);
  // We have two instructions that are not nops: Store and Return.
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArchStoreWithWriteBarrier, s[0]->arch_opcode());
  EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
  EXPECT_EQ(3U, s[0]->InputCount());
  EXPECT_EQ(0U, s[0]->OutputCount());
}

TEST_P(TurboshaftInstructionSelectorStoreWithBarrierTest,
       StoreWithWriteBarrierImmediate) {
  const WriteBarrierKind barrier_kind = GetParam();
  TRACED_FOREACH(int32_t, index, kStoreWithBarrierImmediates) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                    MachineType::AnyTagged());
    m.Store(MachineRepresentation::kTagged, m.Parameter(0),
            m.Int64Constant(index), m.Parameter(1), barrier_kind);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build(kAllExceptNopInstructions);
    // We have two instructions that are not nops: Store and Return.
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArchStoreWithWriteBarrier, s[0]->arch_opcode());
    // With compressed pointers, a store with barrier is a 32-bit str which has
    // a smaller immediate range.
    if (COMPRESS_POINTERS_BOOL && (index > 16380)) {
      EXPECT_EQ(kMode_MRR, s[0]->addressing_mode());
    } else {
      EXPECT_EQ(kMode_MRI, s[0]->addressing_mode());
    }
    EXPECT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(0U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorStoreWithBarrierTest,
                         ::testing::ValuesIn(kWriteBarrierKinds));

TEST_F(TurboshaftInstructionSelectorTest, AtomicStoreWithWriteBarrier) {
  if (v8_flags.disable_write_barriers) return;
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int64(),
                  MachineType::Int64(), MachineType::AnyTagged());
  m.Store(m.Parameter(0), m.Parameter(1), m.Parameter(2),
          StoreOp::Kind::Aligned(BaseTaggedness::kTaggedBase)
              .Atomic(AtomicMemoryOrder::kSeqCst),
          MemoryRepresentation::TaggedPointer(),
          WriteBarrierKind::kFullWriteBarrier);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build(kAllExceptNopInstructions);
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArm64Add, s[0]->arch_opcode());
  EXPECT_EQ(kArchAtomicStoreWithWriteBarrier, s[1]->arch_opcode());
  EXPECT_EQ(kMode_MRR, s[1]->addressing_mode());
  EXPECT_EQ(RecordWriteModeField::decode(s[1]->opcode()),
            RecordWriteMode::kValueIsAny);
}

TEST_F(TurboshaftInstructionSelectorTest, LoadFloat16) {
  StreamBuilder builder(this, MachineType::Float32(), MachineType::Pointer());
  OpIndex load = builder.Load(
      builder.Parameter(0), builder.Int64Constant(2), LoadOp::Kind::Trapping(),
      MemoryRepresentation::Float16(), RegisterRepresentation::Float32());
  builder.Return(load);
  Stream stream = builder.Build();
  ASSERT_EQ(2U, stream.size());
  EXPECT_EQ(kArm64LdrVh, stream[0]->arch_opcode());
  EXPECT_EQ(kMemoryAccessTrapping,
            AccessModeField::decode(stream[0]->opcode()));
  EXPECT_EQ(kArm64Float16ToFloat32, stream[1]->arch_opcode());
  EXPECT_EQ(stream.ToVreg(stream[0]->Output()),
            stream.ToVreg(stream[1]->InputAt(0)));
  EXPECT_EQ(stream.ToVreg(load), stream.ToVreg(stream[1]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, StoreFloat16) {
  StreamBuilder builder(this, MachineType::Int32(), MachineType::Pointer(),
                        MachineType::Float32());
  builder.Store(builder.Parameter(0), builder.Int64Constant(2),
                builder.Parameter(1), StoreOp::Kind::Trapping(),
                MemoryRepresentation::Float16(), kNoWriteBarrier);
  builder.Return(builder.Int32Constant(0));
  Stream stream = builder.Build();
  ASSERT_EQ(2U, stream.size());
  EXPECT_EQ(kArm64Float32ToFloat16, stream[0]->arch_opcode());
  EXPECT_EQ(kArm64StrVh, stream[1]->arch_opcode());
  EXPECT_EQ(kMemoryAccessTrapping,
            AccessModeField::decode(stream[1]->opcode()));
  EXPECT_EQ(stream.ToVreg(builder.Parameter(1)),
            stream.ToVreg(stream[0]->InputAt(0)));
  EXPECT_EQ(stream.ToVreg(stream[0]->Output()),
            stream.ToVreg(stream[1]->InputAt(0)));
}

// -----------------------------------------------------------------------------
// Comparison instructions.

static const MachInst2 kComparisonInstructions[] = {
    {TSBinop::kWord32Equal, "Word32Equal", kArm64Cmp32, MachineType::Int32()},
    {TSBinop::kWord64Equal, "Word64Equal", kArm64Cmp, MachineType::Int64()},
};

using TurboshaftInstructionSelectorComparisonTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorComparisonTest, WithParameters) {
  const MachInst2 cmp = GetParam();
  const MachineType type = cmp.machine_type;
  StreamBuilder m(this, type, type, type);
  m.Return(m.Emit(cmp.op, m.Parameter(0), m.Parameter(1)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(cmp.arch_opcode, s[0]->arch_opcode());
  EXPECT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kFlags_set, s[0]->flags_mode());
  EXPECT_EQ(kEqual, s[0]->flags_condition());
}

TEST_P(TurboshaftInstructionSelectorComparisonTest, WithImmediate) {
  const MachInst2 cmp = GetParam();
  const MachineType type = cmp.machine_type;
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    // Compare with 0 are turned into tst instruction.
    if (imm == 0) continue;
    StreamBuilder m(this, type, type);
    m.Return(m.Emit(cmp.op, m.Parameter(0), BuildConstant(&m, type, imm)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(cmp.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
  }
  TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
    // Compare with 0 are turned into tst instruction.
    if (imm == 0) continue;
    StreamBuilder m(this, type, type);
    m.Return(m.Emit(cmp.op, BuildConstant(&m, type, imm), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(cmp.arch_opcode, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(imm, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorComparisonTest,
                         ::testing::ValuesIn(kComparisonInstructions));

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualWithZero) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Equal(m.Parameter(0), m.Int32Constant(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Equal(m.Int32Constant(0), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64EqualWithZero) {
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(m.Word64Equal(m.Parameter(0), m.Int64Constant(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(m.Word64Equal(m.Int64Constant(0), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualWithWord32Shift) {
  TRACED_FOREACH(Shift, shift, kShiftInstructions) {
    // Skip non 32-bit shifts or ror operations.
    if (shift.mi.machine_type != MachineType::Int32() ||
        shift.mi.arch_opcode == kArm64Ror32) {
      continue;
    }

    TRACED_FORRANGE(int32_t, imm, -32, 63) {
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                      MachineType::Int32());
      OpIndex const p0 = m.Parameter(0);
      OpIndex const p1 = m.Parameter(1);
      OpIndex r = m.Emit(shift.mi.op, p1, m.Int32Constant(imm));
      m.Return(m.Word32Equal(p0, r));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt32(s[0]->InputAt(2)));
      ASSERT_EQ(1U, s[0]->OutputCount());
    }
    TRACED_FORRANGE(int32_t, imm, -32, 63) {
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                      MachineType::Int32());
      OpIndex const p0 = m.Parameter(0);
      OpIndex const p1 = m.Parameter(1);
      OpIndex r = m.Emit(shift.mi.op, p1, m.Int32Constant(imm));
      m.Return(m.Word32Equal(r, p0));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
      EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
      EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt32(s[0]->InputAt(2)));
      ASSERT_EQ(1U, s[0]->OutputCount());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualWithUnsignedExtendByte) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32BitwiseAnd(p1, m.Int32Constant(0xFF));
    m.Return(m.Word32Equal(p0, r));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32BitwiseAnd(p1, m.Int32Constant(0xFF));
    m.Return(m.Word32Equal(r, p0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32EqualWithUnsignedExtendHalfword) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32BitwiseAnd(p1, m.Int32Constant(0xFFFF));
    m.Return(m.Word32Equal(p0, r));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32BitwiseAnd(p1, m.Int32Constant(0xFFFF));
    m.Return(m.Word32Equal(r, p0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_UXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualWithSignedExtendByte) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(p1, m.Int32Constant(24)), m.Int32Constant(24));
    m.Return(m.Word32Equal(p0, r));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(p1, m.Int32Constant(24)), m.Int32Constant(24));
    m.Return(m.Word32Equal(r, p0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualWithSignedExtendHalfword) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(p1, m.Int32Constant(16)), m.Int32Constant(16));
    m.Return(m.Word32Equal(p0, r));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex r = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(p1, m.Int32Constant(16)), m.Int32Constant(16));
    m.Return(m.Word32Equal(r, p0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Operand2_R_SXTH, s[0]->addressing_mode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualZeroWithWord32Equal) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    m.Return(m.Word32Equal(m.Word32Equal(p0, p1), m.Int32Constant(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    m.Return(m.Word32Equal(m.Int32Constant(0), m.Word32Equal(p0, p1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
  }
}

namespace {

struct IntegerCmp {
  MachInst2 mi;
  FlagsCondition cond;
  FlagsCondition commuted_cond;
};

std::ostream& operator<<(std::ostream& os, const IntegerCmp& cmp) {
  return os << cmp.mi;
}

// ARM64 32-bit integer comparison instructions.
const IntegerCmp kIntegerCmpInstructions[] = {
    {{TSBinop::kWord32Equal, "Word32Equal", kArm64Cmp32, MachineType::Int32()},
     kEqual,
     kEqual},
    {{TSBinop::kInt32LessThan, "Int32LessThan", kArm64Cmp32,
      MachineType::Int32()},
     kSignedLessThan,
     kSignedGreaterThan},
    {{TSBinop::kInt32LessThanOrEqual, "Int32LessThanOrEqual", kArm64Cmp32,
      MachineType::Int32()},
     kSignedLessThanOrEqual,
     kSignedGreaterThanOrEqual},
    {{TSBinop::kUint32LessThan, "Uint32LessThan", kArm64Cmp32,
      MachineType::Uint32()},
     kUnsignedLessThan,
     kUnsignedGreaterThan},
    {{TSBinop::kUint32LessThanOrEqual, "Uint32LessThanOrEqual", kArm64Cmp32,
      MachineType::Uint32()},
     kUnsignedLessThanOrEqual,
     kUnsignedGreaterThanOrEqual}};

const IntegerCmp kIntegerCmpEqualityInstructions[] = {
    {{TSBinop::kWord32Equal, "Word32Equal", kArm64Cmp32, MachineType::Int32()},
     kEqual,
     kEqual},
    {{TSBinop::kWord32NotEqual, "Word32NotEqual", kArm64Cmp32,
      MachineType::Int32()},
     kNotEqual,
     kNotEqual}};
}  // namespace

TEST_F(TurboshaftInstructionSelectorTest, Word32CompareNegateWithWord32Shift) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpEqualityInstructions) {
    TRACED_FOREACH(Shift, shift, kShiftInstructions) {
      // Test 32-bit operations. Ignore ROR shifts, as compare-negate does not
      // support them.
      if (shift.mi.machine_type != MachineType::Int32() ||
          shift.mi.arch_opcode == kArm64Ror32) {
        continue;
      }

      TRACED_FORRANGE(int32_t, imm, -32, 63) {
        StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                        MachineType::Int32());
        OpIndex const p0 = m.Parameter(0);
        OpIndex const p1 = m.Parameter(1);
        OpIndex r = m.Emit(shift.mi.op, p1, m.Int32Constant(imm));
        m.Return(m.Emit(cmp.mi.op, p0, m.Word32Sub(m.Int32Constant(0), r)));
        Stream s = m.Build();
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(kArm64Cmn32, s[0]->arch_opcode());
        EXPECT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(shift.mode, s[0]->addressing_mode());
        EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt32(s[0]->InputAt(2)));
        EXPECT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(kFlags_set, s[0]->flags_mode());
        EXPECT_EQ(cmp.cond, s[0]->flags_condition());
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CmpWithImmediateOnLeft) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpInstructions) {
    TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
      // kEqual and kNotEqual trigger the cbz/cbnz optimization, which
      // is tested elsewhere.
      if (cmp.cond == kEqual || cmp.cond == kNotEqual) continue;
      // For signed less than or equal to zero, we generate TBNZ.
      if (cmp.cond == kSignedLessThanOrEqual && imm == 0) continue;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      OpIndex const p0 = m.Parameter(0);
      m.Return(m.Emit(cmp.mi.op, m.Int32Constant(imm), p0));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
      ASSERT_LE(2U, s[0]->InputCount());
      EXPECT_EQ(kFlags_set, s[0]->flags_mode());
      EXPECT_EQ(cmp.commuted_cond, s[0]->flags_condition());
      EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CmnWithImmediateOnLeft) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpEqualityInstructions) {
    TRACED_FOREACH(int32_t, imm, kAddSubImmediates) {
      // kEqual and kNotEqual trigger the cbz/cbnz optimization, which
      // is tested elsewhere.
      if (cmp.cond == kEqual || cmp.cond == kNotEqual) continue;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      OpIndex sub = m.Word32Sub(m.Int32Constant(0), m.Parameter(0));
      m.Return(m.Emit(cmp.mi.op, m.Int32Constant(imm), sub));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Cmn32, s[0]->arch_opcode());
      ASSERT_LE(2U, s[0]->InputCount());
      EXPECT_EQ(kFlags_set, s[0]->flags_mode());
      EXPECT_EQ(cmp.cond, s[0]->flags_condition());
      EXPECT_EQ(imm, s.ToInt32(s[0]->InputAt(1)));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, NegatedImmediateCompareAndOverflow) {
  // Cmp32(x, -1) keeps #-1 immediate (MacroAssembler::Cmp emits cmn w, #1).
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Int32LessThan(m.Parameter(0), m.Int32Constant(-1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-1, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kSignedLessThan, s[0]->flags_condition());
  }
  // Cmp(-4095, x) commutes operand and condition (MacroAssembler::Cmp emits
  // cmn x, #4095).
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int64());
    m.Return(m.Int64LessThan(m.Int64Constant(-4095), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp, s[0]->arch_opcode());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-4095, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(kSignedGreaterThan, s[0]->flags_condition());
  }
  // INT32_MIN cannot be negated as an arithmetic immediate.
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32Equal(
        m.Parameter(0), m.Int32Constant(std::numeric_limits<int32_t>::min())));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_FALSE(s[0]->InputAt(1)->IsImmediate());
  }
  // Int32AddCheckOverflow(x, -6) keeps #-6 immediate (MacroAssembler::Adds
  // emits subs w, w, #6).
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex n = m.Int32AddCheckOverflow(m.Parameter(0), m.Int32Constant(-6));
    m.Return(m.Projection(n, 1));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Add32, s[0]->arch_opcode());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-6, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
  // Int32SubCheckOverflow(x, -6) keeps #-6 immediate (MacroAssembler::Subs
  // emits adds w, w, #6).
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex n = m.Int32SubCheckOverflow(m.Parameter(0), m.Int32Constant(-6));
    m.Return(m.Projection(n, 1));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sub32, s[0]->arch_opcode());
    ASSERT_TRUE(s[0]->InputAt(1)->IsImmediate());
    EXPECT_EQ(-6, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kOverflow, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CmpSignedExtendByteOnLeft) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex extend = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(24)),
        m.Int32Constant(24));
    m.Return(m.Emit(cmp.mi.op, extend, m.Parameter(1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.commuted_cond, s[0]->flags_condition());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CmnSignedExtendByteOnLeft) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpEqualityInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex sub = m.Word32Sub(m.Int32Constant(0), m.Parameter(0));
    OpIndex extend = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(24)),
        m.Int32Constant(24));
    m.Return(m.Emit(cmp.mi.op, extend, sub));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmn32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CmpShiftByImmediateOnLeft) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpInstructions) {
    TRACED_FOREACH(Shift, shift, kShiftInstructions) {
      // Only test relevant shifted operands.
      if (shift.mi.machine_type != MachineType::Int32()) continue;

      // The available shift operand range is `0 <= imm < 32`, but we also test
      // that immediates outside this range are handled properly (modulo-32).
      TRACED_FORRANGE(int, imm, -32, 63) {
        StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                        MachineType::Int32());
        m.Return(
            m.Emit(cmp.mi.op,
                   m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm)),
                   m.Parameter(0)));
        Stream s = m.Build();
        // Cmp does not support ROR shifts.
        if (shift.mi.arch_opcode == kArm64Ror32) {
          ASSERT_EQ(2U, s.size());
          continue;
        }
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
        EXPECT_EQ(shift.mode, s[0]->addressing_mode());
        EXPECT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt64(s[0]->InputAt(2)));
        EXPECT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(kFlags_set, s[0]->flags_mode());
        EXPECT_EQ(cmp.commuted_cond, s[0]->flags_condition());
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CmnShiftByImmediateOnLeft) {
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpEqualityInstructions) {
    TRACED_FOREACH(Shift, shift, kShiftInstructions) {
      // Only test relevant shifted operands.
      if (shift.mi.machine_type != MachineType::Int32()) continue;

      // The available shift operand range is `0 <= imm < 32`, but we also test
      // that immediates outside this range are handled properly (modulo-32).
      TRACED_FORRANGE(int, imm, -32, 63) {
        StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                        MachineType::Int32());
        OpIndex sub = m.Word32Sub(m.Int32Constant(0), m.Parameter(0));
        m.Return(m.Emit(
            cmp.mi.op,
            m.Emit(shift.mi.op, m.Parameter(1), m.Int32Constant(imm)), sub));
        Stream s = m.Build();
        // Cmn does not support ROR shifts.
        if (shift.mi.arch_opcode == kArm64Ror32) {
          ASSERT_EQ(2U, s.size());
          continue;
        }
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(kArm64Cmn32, s[0]->arch_opcode());
        EXPECT_EQ(shift.mode, s[0]->addressing_mode());
        EXPECT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(0x3F & imm, 0x3F & s.ToInt64(s[0]->InputAt(2)));
        EXPECT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(kFlags_set, s[0]->flags_mode());
        EXPECT_EQ(cmp.cond, s[0]->flags_condition());
      }
    }
  }
}

// -----------------------------------------------------------------------------
// Flag-setting add and and instructions.

const IntegerCmp kBinopCmpZeroRightInstructions[] = {
    {{TSBinop::kWord32Equal, "Word32Equal", kArm64Cmp32, MachineType::Int32()},
     kEqual,
     kEqual},
    {{TSBinop::kWord32NotEqual, "Word32NotEqual", kArm64Cmp32,
      MachineType::Int32()},
     kNotEqual,
     kNotEqual},
    {{TSBinop::kInt32LessThan, "Int32LessThan", kArm64Cmp32,
      MachineType::Int32()},
     kNegative,
     kNegative},
    {{TSBinop::kInt32GreaterThanOrEqual, "Int32GreaterThanOrEqual", kArm64Cmp32,
      MachineType::Int32()},
     kPositiveOrZero,
     kPositiveOrZero},
    {{TSBinop::kUint32LessThanOrEqual, "Uint32LessThanOrEqual", kArm64Cmp32,
      MachineType::Int32()},
     kEqual,
     kEqual},
    {{TSBinop::kUint32GreaterThan, "Uint32GreaterThan", kArm64Cmp32,
      MachineType::Int32()},
     kNotEqual,
     kNotEqual}};

const IntegerCmp kBinop64CmpZeroRightInstructions[] = {
    {{TSBinop::kWord64Equal, "Word64Equal", kArm64Cmp, MachineType::Int64()},
     kEqual,
     kEqual},
    {{TSBinop::kWord64NotEqual, "Word64NotEqual", kArm64Cmp,
      MachineType::Int64()},
     kNotEqual,
     kNotEqual},
    {{TSBinop::kInt64LessThan, "Int64LessThan", kArm64Cmp,
      MachineType::Int64()},
     kNegative,
     kNegative},
    {{TSBinop::kInt64GreaterThanOrEqual, "Int64GreaterThanOrEqual", kArm64Cmp,
      MachineType::Int64()},
     kPositiveOrZero,
     kPositiveOrZero},
    {{TSBinop::kUint64LessThanOrEqual, "Uint64LessThanOrEqual", kArm64Cmp,
      MachineType::Int64()},
     kEqual,
     kEqual},
    {{TSBinop::kUint64GreaterThan, "Uint64GreaterThan", kArm64Cmp,
      MachineType::Int64()},
     kNotEqual,
     kNotEqual},
};

const IntegerCmp kBinopCmpZeroLeftInstructions[] = {
    {{TSBinop::kWord32Equal, "Word32Equal", kArm64Cmp32, MachineType::Int32()},
     kEqual,
     kEqual},
    {{TSBinop::kWord32NotEqual, "Word32NotEqual", kArm64Cmp32,
      MachineType::Int32()},
     kNotEqual,
     kNotEqual},
    {{TSBinop::kInt32GreaterThan, "Int32GreaterThan", kArm64Cmp32,
      MachineType::Int32()},
     kNegative,
     kNegative},
    {{TSBinop::kInt32LessThanOrEqual, "Int32LessThanOrEqual", kArm64Cmp32,
      MachineType::Int32()},
     kPositiveOrZero,
     kPositiveOrZero},
    {{TSBinop::kUint32GreaterThanOrEqual, "Uint32GreaterThanOrEqual",
      kArm64Cmp32, MachineType::Int32()},
     kEqual,
     kEqual},
    {{TSBinop::kUint32LessThan, "Uint32LessThan", kArm64Cmp32,
      MachineType::Int32()},
     kNotEqual,
     kNotEqual}};

struct FlagSettingInst {
  MachInst2 mi;
  ArchOpcode no_output_opcode;
};

std::ostream& operator<<(std::ostream& os, const FlagSettingInst& inst) {
  return os << inst.mi.constructor_name;
}

const FlagSettingInst kFlagSettingInstructions[] = {
    {{TSBinop::kWord32Add, "Int32Add", kArm64Add32, MachineType::Int32()},
     kArm64Cmn32},
    {{TSBinop::kWord32BitwiseAnd, "Word32BitwiseAnd", kArm64And32,
      MachineType::Int32()},
     kArm64Tst32}};

using TurboshaftInstructionSelectorFlagSettingTest =
    TurboshaftInstructionSelectorTestWithParam<FlagSettingInst>;

TEST_P(TurboshaftInstructionSelectorFlagSettingTest, CmpZeroRight) {
  const FlagSettingInst inst = GetParam();
  // Add with single user : a cmp instruction.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex binop = m.Emit(inst.mi.op, m.Parameter(0), m.Parameter(1));
    m.Return(m.Emit(cmp.mi.op, binop, m.Int32Constant(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(inst.no_output_opcode, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorFlagSettingTest, CmpZeroLeft) {
  const FlagSettingInst inst = GetParam();
  // Test a cmp with zero on the left-hand side.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroLeftInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex binop = m.Emit(inst.mi.op, m.Parameter(0), m.Parameter(1));
    m.Return(m.Emit(cmp.mi.op, m.Int32Constant(0), binop));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(inst.no_output_opcode, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorFlagSettingTest,
       CmpZeroOnlyUserInBasicBlock) {
  const FlagSettingInst inst = GetParam();
  // Binop with additional users, but in a different basic block.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex binop = m.Emit(inst.mi.op, m.Parameter(0), m.Parameter(1));
    OpIndex comp = m.Emit(cmp.mi.op, binop, m.Int32Constant(0));
    m.Branch(m.Parameter<Word32>(0), a, b);
    m.Bind(a);
    m.Return(binop);
    m.Bind(b);
    m.Return(comp);
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());  // Flag-setting instruction and branch.
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(inst.mi.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorFlagSettingTest, ShiftedOperand) {
  const FlagSettingInst inst = GetParam();
  // Like the test above, but with a shifted input to the binary operator.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex imm = m.Int32Constant(5);
    OpIndex shift = m.Word32ShiftLeft(m.Parameter(1), imm);
    OpIndex binop = m.Emit(inst.mi.op, m.Parameter(0), shift);
    OpIndex comp = m.Emit(cmp.mi.op, binop, m.Int32Constant(0));
    m.Branch(m.Parameter<Word32>(0), a, b);
    m.Bind(a);
    m.Return(binop);
    m.Bind(b);
    m.Return(comp);
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());  // Flag-setting instruction and branch.
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(inst.mi.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(1)), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(5, s.ToInt32(s[0]->InputAt(2)));
    EXPECT_EQ(kMode_Operand2_R_LSL_I, s[0]->addressing_mode());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorFlagSettingTest, UsersInSameBasicBlock) {
  const FlagSettingInst inst = GetParam();
  // Binop with additional users, in the same basic block. We need to make sure
  // we don't try to optimise this case.
  TRACED_FOREACH(IntegerCmp, cmp, kIntegerCmpInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    Block *a = m.NewBlock(), *b = m.NewBlock();
    OpIndex binop = m.Emit(inst.mi.op, m.Parameter(0), m.Parameter(1));
    OpIndex mul = m.Word32Mul(m.Parameter(0), binop);
    OpIndex comp = m.Emit(cmp.mi.op, binop, m.Int32Constant(0));
    m.Branch(m.Parameter<Word32>(0), a, b);
    m.Bind(a);
    m.Return(mul);
    m.Bind(b);
    m.Return(comp);
    Stream s = m.Build();
    ASSERT_EQ(4U, s.size());  // Includes the compare and branch instruction.
    EXPECT_EQ(inst.mi.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_none, s[0]->flags_mode());
    EXPECT_EQ(kArm64Mul32, s[1]->arch_opcode());
    EXPECT_EQ(kArm64Cmp32, s[2]->arch_opcode());
    EXPECT_EQ(kFlags_set, s[2]->flags_mode());
    EXPECT_EQ(cmp.cond, s[2]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorFlagSettingTest, CommuteImmediate) {
  const FlagSettingInst inst = GetParam();
  // Immediate on left hand side of the binary operator.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    // 3 can be an immediate on both arithmetic and logical instructions.
    OpIndex imm = m.Int32Constant(3);
    OpIndex binop = m.Emit(inst.mi.op, imm, m.Parameter(0));
    OpIndex comp = m.Emit(cmp.mi.op, binop, m.Int32Constant(0));
    m.Return(comp);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(inst.no_output_opcode, s[0]->arch_opcode());
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(3, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
  }
}

TEST_P(TurboshaftInstructionSelectorFlagSettingTest, CommuteShift) {
  const FlagSettingInst inst = GetParam();
  // Left-hand side operand shifted by immediate.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    TRACED_FOREACH(Shift, shift, kShiftInstructions) {
      // Only test relevant shifted operands.
      if (shift.mi.machine_type != MachineType::Int32()) continue;

      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                      MachineType::Int32());
      OpIndex imm = m.Int32Constant(5);
      OpIndex shifted_operand = m.Emit(shift.mi.op, m.Parameter(0), imm);
      OpIndex binop = m.Emit(inst.mi.op, shifted_operand, m.Parameter(1));
      OpIndex comp = m.Emit(cmp.mi.op, binop, m.Int32Constant(0));
      m.Return(comp);
      Stream s = m.Build();
      // Cmn does not support ROR shifts.
      if (inst.no_output_opcode == kArm64Cmn32 &&
          shift.mi.arch_opcode == kArm64Ror32) {
        ASSERT_EQ(2U, s.size());
        continue;
      }
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(inst.no_output_opcode, s[0]->arch_opcode());
      EXPECT_EQ(shift.mode, s[0]->addressing_mode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(5, s.ToInt64(s[0]->InputAt(2)));
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(kFlags_set, s[0]->flags_mode());
      EXPECT_EQ(cmp.cond, s[0]->flags_condition());
    }
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorFlagSettingTest,
                         ::testing::ValuesIn(kFlagSettingInstructions));

TEST_F(TurboshaftInstructionSelectorTest, TstInvalidImmediate) {
  // Make sure we do not generate an invalid immediate for TST.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    // 5 is not a valid constant for TST.
    OpIndex imm = m.Int32Constant(5);
    OpIndex binop = m.Word32BitwiseAnd(imm, m.Parameter(0));
    OpIndex comp = m.Emit(cmp.mi.op, binop, m.Int32Constant(0));
    m.Return(comp);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_NE(InstructionOperand::IMMEDIATE, s[0]->InputAt(0)->kind());
    EXPECT_NE(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CommuteAddsExtend) {
  // Extended left-hand side operand.
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex extend = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(24)),
        m.Int32Constant(24));
    OpIndex binop = m.Word32Add(extend, m.Parameter(1));
    m.Return(m.Emit(cmp.mi.op, binop, m.Int32Constant(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Cmn32, s[0]->arch_opcode());
    EXPECT_EQ(kFlags_set, s[0]->flags_mode());
    EXPECT_EQ(cmp.cond, s[0]->flags_condition());
    EXPECT_EQ(kMode_Operand2_R_SXTB, s[0]->addressing_mode());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ComparisonWithPowerOf2) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint64());
    const int64_t c = 1ULL << 63;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint64GreaterThanOrEqual(p, m.Int64Constant(c)));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, 1 + ~s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint64());
    const int64_t c = 1ULL << 53;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint64LessThan(p, m.Int64Constant(c)));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, 1 + ~s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint64());
    const int64_t c = (1ULL << 41) - 1;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint64GreaterThan(p, m.Int64Constant(c)));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, ~s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint64());
    const int64_t c = (1ULL << 33) - 1;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint64LessThanOrEqual(p, m.Int64Constant(c)));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, ~s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint64());
    const int64_t c = 1ULL << 57;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint64LessThanOrEqual(m.Int64Constant(c), p));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, 1 + ~s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint32());
    const int32_t c = 1UL << 31;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint32GreaterThanOrEqual(p, m.Int32Constant(c)));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_EQ(kNotEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, 1 + ~s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Uint32());
    const int32_t c = (1UL << 21) - 1;
    const OpIndex p = m.Parameter(0);

    m.Return(m.Uint32LessThanOrEqual(p, m.Int32Constant(c)));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Tst32, s[0]->arch_opcode());
    EXPECT_EQ(kEqual, s[0]->flags_condition());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->InputAt(0)), s.ToVreg(p));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, ~s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

// -----------------------------------------------------------------------------
// Miscellaneous

static const MachInst2 kLogicalWithNotRHSs[] = {
    {TSBinop::kWord32BitwiseAnd, "Word32BitwiseAnd", kArm64Bic32,
     MachineType::Int32()},
    {TSBinop::kWord64BitwiseAnd, "Word64BitwiseAnd", kArm64Bic,
     MachineType::Int64()},
    {TSBinop::kWord32BitwiseOr, "Word32BitwiseOr", kArm64Orn32,
     MachineType::Int32()},
    {TSBinop::kWord64BitwiseOr, "Word64BitwiseOr", kArm64Orn,
     MachineType::Int64()},
    {TSBinop::kWord32BitwiseXor, "Word32BitwiseXor", kArm64Eon32,
     MachineType::Int32()},
    {TSBinop::kWord64BitwiseXor, "Word64BitwiseXor", kArm64Eon,
     MachineType::Int64()}};

using TurboshaftInstructionSelectorLogicalWithNotRHSTest =
    TurboshaftInstructionSelectorTestWithParam<MachInst2>;

TEST_P(TurboshaftInstructionSelectorLogicalWithNotRHSTest, Parameter) {
  const MachInst2 inst = GetParam();
  const MachineType type = inst.machine_type;
  // Test cases where RHS is Xor(x, -1).
  {
    StreamBuilder m(this, type, type, type);
    if (type == MachineType::Int32()) {
      m.Return(m.Emit(inst.op, m.Parameter(0),
                      m.Word32BitwiseXor(m.Parameter(1), m.Int32Constant(-1))));
    } else {
      ASSERT_EQ(MachineType::Int64(), type);
      m.Return(m.Emit(inst.op, m.Parameter(0),
                      m.Word64BitwiseXor(m.Parameter(1), m.Int64Constant(-1))));
    }
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type);
    if (type == MachineType::Int32()) {
      m.Return(m.Emit(inst.op,
                      m.Word32BitwiseXor(m.Parameter(0), m.Int32Constant(-1)),
                      m.Parameter(1)));
    } else {
      ASSERT_EQ(MachineType::Int64(), type);
      m.Return(m.Emit(inst.op,
                      m.Word64BitwiseXor(m.Parameter(0), m.Int64Constant(-1)),
                      m.Parameter(1)));
    }
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  // Test cases where RHS is Not(x).
  {
    StreamBuilder m(this, type, type, type);
    if (type == MachineType::Int32()) {
      m.Return(
          m.Emit(inst.op, m.Parameter(0), m.Word32BitwiseNot(m.Parameter(1))));
    } else {
      ASSERT_EQ(MachineType::Int64(), type);
      m.Return(
          m.Emit(inst.op, m.Parameter(0), m.Word64BitwiseNot(m.Parameter(1))));
    }
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, type, type, type);
    if (type == MachineType::Int32()) {
      m.Return(
          m.Emit(inst.op, m.Word32BitwiseNot(m.Parameter(0)), m.Parameter(1)));
    } else {
      ASSERT_EQ(MachineType::Int64(), type);
      m.Return(
          m.Emit(inst.op, m.Word64BitwiseNot(m.Parameter(0)), m.Parameter(1)));
    }
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(inst.arch_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorLogicalWithNotRHSTest,
                         ::testing::ValuesIn(kLogicalWithNotRHSs));

TEST_F(TurboshaftInstructionSelectorTest, Word32BitwiseNotWithParameter) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
  m.Return(m.Word32BitwiseNot(m.Parameter(0)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Not32, s[0]->arch_opcode());
  EXPECT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64NotWithParameter) {
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
  m.Return(m.Word64BitwiseNot(m.Parameter(0)));
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Not, s[0]->arch_opcode());
  EXPECT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(1U, s[0]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32BitwiseXorMinusOneWithParameter) {
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32BitwiseXor(m.Parameter(0), m.Int32Constant(-1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Not32, s[0]->arch_opcode());
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    m.Return(m.Word32BitwiseXor(m.Int32Constant(-1), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Not32, s[0]->arch_opcode());
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64XorMinusOneWithParameter) {
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(m.Word64BitwiseXor(m.Parameter(0), m.Int64Constant(-1)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Not, s[0]->arch_opcode());
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    m.Return(m.Word64BitwiseXor(m.Int64Constant(-1), m.Parameter(0)));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Not, s[0]->arch_opcode());
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32ShiftRightLogicalWithWord32AndWithImmediate) {
  // The available shift operand range is `0 <= imm < 32`, but we also test
  // that immediates outside this range are handled properly (modulo-32).
  TRACED_FORRANGE(int32_t, shift, -32, 63) {
    int32_t lsb = shift & 0x1F;
    TRACED_FORRANGE(int32_t, width, 1, 32 - lsb) {
      uint32_t jnk = rng()->NextInt();
      jnk = (lsb > 0) ? (jnk >> (32 - lsb)) : 0;
      uint32_t msk = ((0xFFFFFFFFu >> (32 - width)) << lsb) | jnk;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      m.Return(m.Word32ShiftRightLogical(
          m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(msk)),
          m.Int32Constant(shift)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx32, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt32(s[0]->InputAt(1)));
      EXPECT_EQ(width, s.ToInt32(s[0]->InputAt(2)));
    }
  }
  TRACED_FORRANGE(int32_t, shift, -32, 63) {
    int32_t lsb = shift & 0x1F;
    TRACED_FORRANGE(int32_t, width, 1, 32 - lsb) {
      uint32_t jnk = rng()->NextInt();
      jnk = (lsb > 0) ? (jnk >> (32 - lsb)) : 0;
      uint32_t msk = ((0xFFFFFFFFu >> (32 - width)) << lsb) | jnk;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      m.Return(m.Word32ShiftRightLogical(
          m.Word32BitwiseAnd(m.Int32Constant(msk), m.Parameter(0)),
          m.Int32Constant(shift)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx32, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt32(s[0]->InputAt(1)));
      EXPECT_EQ(width, s.ToInt32(s[0]->InputAt(2)));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64ShiftRightLogicalWithWord64AndWithImmediate) {
  // The available shift operand range is `0 <= imm < 64`, but we also test
  // that immediates outside this range are handled properly (modulo-64).
  TRACED_FORRANGE(int32_t, shift, -64, 127) {
    int32_t lsb = shift & 0x3F;
    TRACED_FORRANGE(int32_t, width, 1, 64 - lsb) {
      uint64_t jnk = rng()->NextInt64();
      jnk = (lsb > 0) ? (jnk >> (64 - lsb)) : 0;
      uint64_t msk =
          ((uint64_t{0xFFFFFFFFFFFFFFFF} >> (64 - width)) << lsb) | jnk;
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
      m.Return(m.Word64ShiftRightLogical(
          m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(msk)),
          m.Int32Constant(shift)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt64(s[0]->InputAt(1)));
      EXPECT_EQ(width, s.ToInt64(s[0]->InputAt(2)));
    }
  }
  TRACED_FORRANGE(int32_t, shift, -64, 127) {
    int32_t lsb = shift & 0x3F;
    TRACED_FORRANGE(int32_t, width, 1, 64 - lsb) {
      uint64_t jnk = rng()->NextInt64();
      jnk = (lsb > 0) ? (jnk >> (64 - lsb)) : 0;
      uint64_t msk =
          ((uint64_t{0xFFFFFFFFFFFFFFFF} >> (64 - width)) << lsb) | jnk;
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
      m.Return(m.Word64ShiftRightLogical(
          m.Word64BitwiseAnd(m.Int64Constant(msk), m.Parameter(0)),
          m.Int32Constant(shift)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt64(s[0]->InputAt(1)));
      EXPECT_EQ(width, s.ToInt64(s[0]->InputAt(2)));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32AndWithImmediateWithWord32ShiftRightLogical) {
  // The available shift operand range is `0 <= imm < 32`, but we also test
  // that immediates outside this range are handled properly (modulo-32).
  TRACED_FORRANGE(int32_t, shift, -32, 63) {
    int32_t lsb = shift & 0x1F;
    TRACED_FORRANGE(int32_t, width, 1, 31) {
      uint32_t msk = (1u << width) - 1;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      m.Return(m.Word32BitwiseAnd(
          m.Word32ShiftRightLogical(m.Parameter(0), m.Int32Constant(shift)),
          m.Int32Constant(msk)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx32, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt32(s[0]->InputAt(1)));
      int32_t actual_width = (lsb + width > 32) ? (32 - lsb) : width;
      EXPECT_EQ(actual_width, s.ToInt32(s[0]->InputAt(2)));
    }
  }
  TRACED_FORRANGE(int32_t, shift, -32, 63) {
    int32_t lsb = shift & 0x1F;
    TRACED_FORRANGE(int32_t, width, 1, 31) {
      uint32_t msk = (1u << width) - 1;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      m.Return(m.Word32BitwiseAnd(
          m.Int32Constant(msk),
          m.Word32ShiftRightLogical(m.Parameter(0), m.Int32Constant(shift))));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx32, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt32(s[0]->InputAt(1)));
      int32_t actual_width = (lsb + width > 32) ? (32 - lsb) : width;
      EXPECT_EQ(actual_width, s.ToInt32(s[0]->InputAt(2)));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64AndWithImmediateWithWord64ShiftRightLogical) {
  // The available shift operand range is `0 <= imm < 64`, but we also test
  // that immediates outside this range are handled properly (modulo-64).
  TRACED_FORRANGE(int32_t, shift, -64, 127) {
    int64_t lsb = shift & 0x3F;
    TRACED_FORRANGE(int64_t, width, 1, 63) {
      uint64_t msk = (uint64_t{1} << width) - 1;
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
      m.Return(m.Word64BitwiseAnd(
          m.Word64ShiftRightLogical(m.Parameter(0), m.Int32Constant(shift)),
          m.Int64Constant(msk)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt64(s[0]->InputAt(1)));
      int64_t actual_width = (lsb + width > 64) ? (64 - lsb) : width;
      EXPECT_EQ(actual_width, s.ToInt64(s[0]->InputAt(2)));
    }
  }
  TRACED_FORRANGE(int32_t, shift, -64, 127) {
    int64_t lsb = shift & 0x3F;
    TRACED_FORRANGE(int64_t, width, 1, 63) {
      uint64_t msk = (uint64_t{1} << width) - 1;
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
      m.Return(m.Word64BitwiseAnd(
          m.Int64Constant(msk),
          m.Word64ShiftRightLogical(m.Parameter(0), m.Int32Constant(shift))));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      EXPECT_EQ(kArm64Ubfx, s[0]->arch_opcode());
      ASSERT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(lsb, s.ToInt64(s[0]->InputAt(1)));
      int64_t actual_width = (lsb + width > 64) ? (64 - lsb) : width;
      EXPECT_EQ(actual_width, s.ToInt64(s[0]->InputAt(2)));
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32MulHighWithParameters) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                  MachineType::Int32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n = m.Int32MulOverflownBits(p0, p1);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kArm64Lsr, s[1]->arch_opcode());
  ASSERT_EQ(2U, s[1]->InputCount());
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(32, s.ToInt64(s[1]->InputAt(1)));
  ASSERT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[1]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Word32MulHighWithSar) {
  TRACED_FORRANGE(int32_t, shift, -32, 63) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex const n = m.Word32ShiftRightArithmetic(
        m.Int32MulOverflownBits(p0, p1), m.Int32Constant(shift));
    m.Return(n);
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kArm64Asr, s[1]->arch_opcode());
    ASSERT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ((shift & 0x1F) + 32, s.ToInt64(s[1]->InputAt(1)));
    ASSERT_EQ(1U, s[1]->OutputCount());
    EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[1]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32MulHighWithSarAndChangeUint32ToUint64) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Int32(),
                  MachineType::Int32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const sar = m.Word32ShiftRightArithmetic(
      m.Int32MulOverflownBits(p0, p1), m.Int32Constant(1));
  OpIndex const n = m.ChangeUint32ToUint64(sar);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Asr, s[1]->arch_opcode());
  EXPECT_EQ(kArm64Mov32, s[2]->arch_opcode());
}

TEST_F(TurboshaftInstructionSelectorTest, Word32MulHighWithAdd) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                  MachineType::Int32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const a = m.Word32Add(m.Int32MulOverflownBits(p0, p1), p0);
  // Test only one shift constant here, as we're only interested in it being a
  // 32-bit operation; the shift amount is irrelevant.
  OpIndex const n = m.Word32ShiftRightArithmetic(a, m.Int32Constant(1));
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArm64Smull, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
  EXPECT_EQ(kMode_Operand2_R_ASR_I, s[1]->addressing_mode());
  ASSERT_EQ(3U, s[1]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[1]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(1)));
  EXPECT_EQ(32, s.ToInt64(s[1]->InputAt(2)));
  ASSERT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(kArm64Asr32, s[2]->arch_opcode());
  ASSERT_EQ(2U, s[2]->InputCount());
  EXPECT_EQ(s.ToVreg(s[1]->Output()), s.ToVreg(s[2]->InputAt(0)));
  EXPECT_EQ(1, s.ToInt64(s[2]->InputAt(1)));
  ASSERT_EQ(1U, s[2]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[2]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Uint32MulHighWithShr) {
  TRACED_FORRANGE(int32_t, shift, -32, 63) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const p1 = m.Parameter(1);
    OpIndex const n = m.Word32ShiftRightLogical(
        m.Uint32MulOverflownBits(p0, p1), m.Int32Constant(shift));
    m.Return(n);
    Stream s = m.Build();
    ASSERT_EQ(2U, s.size());
    EXPECT_EQ(kArm64Umull, s[0]->arch_opcode());
    ASSERT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(kArm64Lsr, s[1]->arch_opcode());
    ASSERT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(s.ToVreg(s[0]->Output()), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ((shift & 0x1F) + 32, s.ToInt64(s[1]->InputAt(1)));
    ASSERT_EQ(1U, s[1]->OutputCount());
    EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[1]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64MulWideSigned) {
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                  MachineType::Int64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Word64Pair> mul = m.Word64MulWide(p0, p1, Word64MulWideOp::Kind::kSigned);
  OpIndex low = m.Projection(mul, 0);
  m.Return(low);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Mul, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64MulWideSignedWithLoad) {
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                  MachineType::Pointer());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Word64> load = m.Load(MachineType::Int64(), p1);
  V<Tuple<Word64, Word64>> mul =
      m.Word64MulWide(p0, load, Word64MulWideOp::Kind::kSigned);
  OpIndex low = m.Projection(mul, 0);
  m.Return(low);
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Ldr, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Mul, s[1]->arch_opcode());
  ASSERT_EQ(2U, s[1]->InputCount());
  ASSERT_EQ(1U, s[1]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64MulWideUnsigned) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Uint64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Tuple<Word64, Word64>> mul =
      m.Word64MulWide(p0, p1, Word64MulWideOp::Kind::kUnsigned);
  OpIndex low = m.Projection(mul, 0);
  m.Return(low);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Mul, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64MulWideUnsignedWithLoad) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Pointer());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Word64> load = m.Load(MachineType::Uint64(), p1);
  V<Tuple<Word64, Word64>> mul =
      m.Word64MulWide(p0, load, Word64MulWideOp::Kind::kUnsigned);
  OpIndex low = m.Projection(mul, 0);
  m.Return(low);
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Ldr, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Mul, s[1]->arch_opcode());
  ASSERT_EQ(2U, s[1]->InputCount());
  ASSERT_EQ(1U, s[1]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64MulWideSignedWithHighProjection) {
  StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                  MachineType::Int64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Tuple<Word64, Word64>> mul =
      m.Word64MulWide(p0, p1, Word64MulWideOp::Kind::kSigned);
  OpIndex high = m.Projection(mul, 1);
  m.Return(high);
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Mul, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Smulh, s[1]->arch_opcode());
  ASSERT_EQ(2U, s[1]->InputCount());
  ASSERT_EQ(1U, s[1]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word64MulWideUnsignedWithHighProjection) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Uint64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Tuple<Word64, Word64>> mul =
      m.Word64MulWide(p0, p1, Word64MulWideOp::Kind::kUnsigned);
  OpIndex high = m.Projection(mul, 1);
  m.Return(high);
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Mul, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Umulh, s[1]->arch_opcode());
  ASSERT_EQ(2U, s[1]->InputCount());
  ASSERT_EQ(1U, s[1]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Word32SarWithWord32Shl) {
  TRACED_FORRANGE(int32_t, shift, 1, 31) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const r = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(p0, m.Int32Constant(shift)), m.Int32Constant(shift));
    m.Return(r);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sbfx32, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->Output()));
  }
  TRACED_FORRANGE(int32_t, shift, 1, 31) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const r = m.Word32ShiftRightArithmetic(
        m.Word32ShiftLeft(p0, m.Int32Constant(shift + 32)),
        m.Int32Constant(shift + 64));
    m.Return(r);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Sbfx32, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest,
       Word32ShiftRightLogicalWithWord32Shl) {
  TRACED_FORRANGE(int32_t, shift, 1, 31) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const r = m.Word32ShiftRightLogical(
        m.Word32ShiftLeft(p0, m.Int32Constant(shift)), m.Int32Constant(shift));
    m.Return(r);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ubfx32, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->Output()));
  }
  TRACED_FORRANGE(int32_t, shift, 1, 31) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex const p0 = m.Parameter(0);
    OpIndex const r = m.Word32ShiftRightLogical(
        m.Word32ShiftLeft(p0, m.Int32Constant(shift + 32)),
        m.Int32Constant(shift + 64));
    m.Return(r);
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ubfx32, s[0]->arch_opcode());
    ASSERT_EQ(3U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    ASSERT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->Output()));
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32ShlWithWord32And) {
  // Test Shl(And(x, mask), shift) -> UBFIZ32
  TRACED_FORRANGE(int32_t, shift, 1, 31) {
    TRACED_FORRANGE(int32_t, width, 1, 32 - shift) {
      uint32_t msk = (uint32_t{1} << width) - 1;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      m.Return(m.Word32ShiftLeft(
          m.Word32BitwiseAnd(m.Parameter(0), m.Int32Constant(msk)),
          m.Int32Constant(shift)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      if (width + shift == 32) {
        EXPECT_EQ(kArm64Lsl32, s[0]->arch_opcode());
        ASSERT_EQ(2U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
      } else {
        EXPECT_EQ(kArm64Ubfiz32, s[0]->arch_opcode());
        ASSERT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
        EXPECT_EQ(width, s.ToInt32(s[0]->InputAt(2)));
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32AndWithWord32Shl) {
  // Test And(Lsl(x, shift), mask) -> UBFIZ32
  TRACED_FORRANGE(int32_t, shift, 1, 31) {
    TRACED_FORRANGE(int32_t, width, 1, 32 - shift) {
      uint32_t msk = ((uint32_t{1} << width) - 1) << shift;
      StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
      m.Return(m.Word32BitwiseAnd(
          m.Word32ShiftLeft(m.Parameter(0), m.Int32Constant(shift)),
          m.Int32Constant(msk)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      if (width + shift == 32) {
        EXPECT_EQ(kArm64Lsl32, s[0]->arch_opcode());
        ASSERT_EQ(2U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
      } else {
        EXPECT_EQ(kArm64Ubfiz32, s[0]->arch_opcode());
        ASSERT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
        EXPECT_EQ(width, s.ToInt32(s[0]->InputAt(2)));
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word32Clz) {
  StreamBuilder m(this, MachineType::Uint32(), MachineType::Uint32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const n = m.Word32CountLeadingZeros(p0);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Clz32, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float32Abs) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const n = m.Float32Abs(p0);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float32Abs, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64Abs) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const n = m.Float64Abs(p0);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Abs, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float32Abd) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32(),
                  MachineType::Float32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const fsub = m.Float32Sub(p0, p1);
  OpIndex const fabs = m.Float32Abs(fsub);
  m.Return(fabs);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float32Abd, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(fabs), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64Abd) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64(),
                  MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const fsub = m.Float64Sub(p0, p1);
  OpIndex const fabs = m.Float64Abs(fsub);
  m.Return(fabs);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Abd, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(fabs), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64Max) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64(),
                  MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n = m.Float64Max(p0, p1);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Max, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64Min) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64(),
                  MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n = m.Float64Min(p0, p1);
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Min, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float32Neg) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const n = m.Float32Negate(m.Parameter(0));
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float32Neg, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64Neg) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const n = m.Float64Negate(m.Parameter(0));
  m.Return(n);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Neg, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float32NegWithMul) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32(),
                  MachineType::Float32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n1 = m.Float32Mul(p0, p1);
  OpIndex const n2 = m.Float32Negate(n1);
  m.Return(n2);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float32Fnmul, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n2), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64NegWithMul) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64(),
                  MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n1 = m.Float64Mul(p0, p1);
  OpIndex const n2 = m.Float64Negate(n1);
  m.Return(n2);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Fnmul, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n2), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float32MulWithNeg) {
  StreamBuilder m(this, MachineType::Float32(), MachineType::Float32(),
                  MachineType::Float32());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n1 = m.Float32Negate(p0);
  OpIndex const n2 = m.Float32Mul(n1, p1);
  m.Return(n2);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float32Fnmul, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n2), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, Float64MulWithNeg) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64(),
                  MachineType::Float64());
  OpIndex const p0 = m.Parameter(0);
  OpIndex const p1 = m.Parameter(1);
  OpIndex const n1 = m.Float64Negate(p0);
  OpIndex const n2 = m.Float64Mul(n1, p1);
  m.Return(n2);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Float64Fnmul, s[0]->arch_opcode());
  ASSERT_EQ(2U, s[0]->InputCount());
  EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
  EXPECT_EQ(s.ToVreg(p1), s.ToVreg(s[0]->InputAt(1)));
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(n2), s.ToVreg(s[0]->Output()));
}

TEST_F(TurboshaftInstructionSelectorTest, LoadAndShiftRight) {
  {
    int32_t immediates[] = {-256, -255, -3,   -2,   -1,    0,    1,
                            2,    3,    255,  256,  260,   4096, 4100,
                            8192, 8196, 3276, 3280, 16376, 16380};
    TRACED_FOREACH(int32_t, index, immediates) {
      StreamBuilder m(this, MachineType::Uint64(), MachineType::Pointer());
      OpIndex const load = m.Load(MachineType::Uint64(), m.Parameter(0),
                                  m.Int64Constant(index - 4));
      OpIndex const sar =
          m.Word64ShiftRightArithmetic(load, m.Int32Constant(32));
      // Make sure we don't fold the shift into the following add:
      m.Return(m.Word64Add(sar, m.Parameter(0)));
      Stream s = m.Build();
      ASSERT_EQ(2U, s.size());
      EXPECT_EQ(kArm64Ldrsw, s[0]->arch_opcode());
      EXPECT_EQ(kMode_MRI, s[0]->addressing_mode());
      EXPECT_EQ(2U, s[0]->InputCount());
      EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
      ASSERT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
      EXPECT_EQ(index, s.ToInt32(s[0]->InputAt(1)));
      ASSERT_EQ(1U, s[0]->OutputCount());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CompareAgainstZero32) {
  TRACED_FOREACH(IntegerCmp, cmp, kBinopCmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    OpIndex const param = m.Parameter(0);
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Emit<Word32>(cmp.mi.op, param, m.Int32Constant(0)), a, b);
    m.Bind(a);
    m.Return(m.Int32Constant(1));
    m.Bind(b);
    m.Return(m.Int32Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(param), s.ToVreg(s[0]->InputAt(0)));
    if (cmp.cond == kNegative || cmp.cond == kPositiveOrZero) {
      EXPECT_EQ(kArm64TestAndBranch32, s[0]->arch_opcode());
      EXPECT_EQ(4U, s[0]->InputCount());  // The labels are also inputs.
      EXPECT_EQ((cmp.cond == kNegative) ? kNotEqual : kEqual,
                s[0]->flags_condition());
      EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
      EXPECT_EQ(31, s.ToInt32(s[0]->InputAt(1)));
    } else {
      EXPECT_EQ(kArm64CompareAndBranch32, s[0]->arch_opcode());
      EXPECT_EQ(3U, s[0]->InputCount());  // The labels are also inputs.
      EXPECT_EQ(cmp.cond, s[0]->flags_condition());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CompareAgainstZero64) {
  TRACED_FOREACH(IntegerCmp, cmp, kBinop64CmpZeroRightInstructions) {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    OpIndex const param = m.Parameter(0);
    Block *a = m.NewBlock(), *b = m.NewBlock();
    m.Branch(m.Emit<Word32>(cmp.mi.op, param, m.Int64Constant(0)), a, b);
    m.Bind(a);
    m.Return(m.Int64Constant(1));
    m.Bind(b);
    m.Return(m.Int64Constant(0));
    Stream s = m.Build();
    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(param), s.ToVreg(s[0]->InputAt(0)));
    if (cmp.cond == kNegative || cmp.cond == kPositiveOrZero) {
      EXPECT_EQ(kArm64TestAndBranch, s[0]->arch_opcode());
      EXPECT_EQ(4U, s[0]->InputCount());  // The labels are also inputs.
      EXPECT_EQ((cmp.cond == kNegative) ? kNotEqual : kEqual,
                s[0]->flags_condition());
      EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
      EXPECT_EQ(63, s.ToInt32(s[0]->InputAt(1)));
    } else {
      EXPECT_EQ(kArm64CompareAndBranch, s[0]->arch_opcode());
      EXPECT_EQ(3U, s[0]->InputCount());  // The labels are also inputs.
      EXPECT_EQ(cmp.cond, s[0]->flags_condition());
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, CompareFloat64HighLessThanZero64) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Float64());
  OpIndex const param = m.Parameter(0);
  OpIndex const high = m.Float64ExtractHighWord32(param);
  Block *a = m.NewBlock(), *b = m.NewBlock();
  m.Branch(m.Int32LessThan(high, m.Int32Constant(0)), a, b);
  m.Bind(a);
  m.Return(m.Int32Constant(1));
  m.Bind(b);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64U64MoveFloat64, s[0]->arch_opcode());
  EXPECT_EQ(kArm64TestAndBranch, s[1]->arch_opcode());
  EXPECT_EQ(kNotEqual, s[1]->flags_condition());
  EXPECT_EQ(4U, s[1]->InputCount());
  EXPECT_EQ(InstructionOperand::IMMEDIATE, s[1]->InputAt(1)->kind());
  EXPECT_EQ(63, s.ToInt32(s[1]->InputAt(1)));
}

TEST_F(TurboshaftInstructionSelectorTest,
       CompareFloat64HighGreaterThanOrEqualZero64) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Float64());
  OpIndex const param = m.Parameter(0);
  OpIndex const high = m.Float64ExtractHighWord32(param);
  Block *a = m.NewBlock(), *b = m.NewBlock();
  m.Branch(m.Int32GreaterThanOrEqual(high, m.Int32Constant(0)), a, b);
  m.Bind(a);
  m.Return(m.Int32Constant(1));
  m.Bind(b);
  m.Return(m.Int32Constant(0));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64U64MoveFloat64, s[0]->arch_opcode());
  EXPECT_EQ(kArm64TestAndBranch, s[1]->arch_opcode());
  EXPECT_EQ(kEqual, s[1]->flags_condition());
  EXPECT_EQ(4U, s[1]->InputCount());
  EXPECT_EQ(InstructionOperand::IMMEDIATE, s[1]->InputAt(1)->kind());
  EXPECT_EQ(63, s.ToInt32(s[1]->InputAt(1)));
}

TEST_F(TurboshaftInstructionSelectorTest, ExternalReferenceLoad1) {
  // Test offsets we can use kMode_Root for.
  const int64_t kOffsets[] = {0, 1, 4, INT32_MIN, INT32_MAX};
  TRACED_FOREACH(int64_t, offset, kOffsets) {
    StreamBuilder m(this, MachineType::Int64());
    ExternalReference reference =
        base::bit_cast<ExternalReference>(isolate()->isolate_root() + offset);
    OpIndex const value =
        m.Load(MachineType::Int64(), m.ExternalConstant(reference));
    m.Return(value);

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Ldr, s[0]->arch_opcode());
    EXPECT_EQ(kMode_Root, s[0]->addressing_mode());
    EXPECT_EQ(1U, s[0]->InputCount());
    EXPECT_EQ(s.ToInt64(s[0]->InputAt(0)), offset);
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, ExternalReferenceLoad2) {
  // Offset too large, we cannot use kMode_Root.
  StreamBuilder m(this, MachineType::Int64());
  int64_t offset = 0x100000000;
  ExternalReference reference =
      base::bit_cast<ExternalReference>(isolate()->isolate_root() + offset);
  OpIndex const value =
      m.Load(MachineType::Int64(), m.ExternalConstant(reference));
  m.Return(value);

  Stream s = m.Build();

  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Ldr, s[0]->arch_opcode());
  EXPECT_NE(kMode_Root, s[0]->addressing_mode());
}

namespace {
// Builds a call with the specified signature and nodes as arguments.
// Then checks that the correct number of kArm64Poke and kArm64PokePair were
// generated, counting the kArm64ClaimPoke and kArm64ClaimPokePair variants
// that claim the stack space with their store. Exactly one of those replaces
// kArm64Claim unless the claim is too large for a pre-indexed address.
void TestPokePair(TurboshaftInstructionSelectorTest::StreamBuilder* m,
                  Zone* zone, MachineSignature::Builder* builder,
                  base::Vector<const OpIndex> args, int expected_poke_pair,
                  int expected_poke, bool expect_claim_with_store = true) {
  auto call_descriptor = TurboshaftInstructionSelectorTest::StreamBuilder::
      MakeSimpleTSCallDescriptor(zone, builder->Get());

  OpIndex callee = m->Int64Constant(0);
  m->Call(callee, OpIndex::Invalid(), args, call_descriptor);
  m->Return(m->UndefinedConstant());

  auto s = m->Build();
  int num_poke_pair = 0;
  int num_poke = 0;
  int num_claim = 0;
  int num_claim_with_store = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    switch (s[i]->arch_opcode()) {
      case kArm64PokePair:
        num_poke_pair++;
        break;
      case kArm64ClaimPokePair:
        num_poke_pair++;
        num_claim_with_store++;
        break;
      case kArm64Poke:
        num_poke++;
        break;
      case kArm64ClaimPoke:
        num_poke++;
        num_claim_with_store++;
        break;
      case kArm64Claim:
        num_claim++;
        break;
      default:
        break;
    }
  }

  EXPECT_EQ(expected_poke_pair, num_poke_pair);
  EXPECT_EQ(expected_poke, num_poke);
  EXPECT_EQ(expect_claim_with_store ? 1 : 0, num_claim_with_store);
  EXPECT_EQ(expect_claim_with_store ? 0 : 1, num_claim);
}
}  // namespace

TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsInt32) {
  {
    MachineSignature::Builder builder(zone(), 0, 3);
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Int32());

    StreamBuilder m(this, MachineType::AnyTagged());
    OpIndex nodes[] = {
        m.Int32Constant(0),
        m.Int32Constant(0),
        m.Int32Constant(0),
    };

    // Note: The `+ 1` here comes from the padding slot, which is stored
    // together with the last parameter.
    const int expected_poke_pair = 1 + 1;
    const int expected_poke = 0;

    TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
                 expected_poke_pair, expected_poke);
  }

  {
    MachineSignature::Builder builder(zone(), 0, 4);
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Int32());

    StreamBuilder m(this, MachineType::AnyTagged());
    OpIndex nodes[] = {
        m.Int32Constant(0),
        m.Int32Constant(0),
        m.Int32Constant(0),
        m.Int32Constant(0),
    };

    const int expected_poke_pair = 2;
    const int expected_poke = 0;

    TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
                 expected_poke_pair, expected_poke);
  }
}

TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsInt64) {
  MachineSignature::Builder builder(zone(), 0, 4);
  builder.AddParam(MachineType::Int64());
  builder.AddParam(MachineType::Int64());
  builder.AddParam(MachineType::Int64());
  builder.AddParam(MachineType::Int64());

  StreamBuilder m(this, MachineType::AnyTagged());
  OpIndex nodes[] = {
      m.Int64Constant(0),
      m.Int64Constant(0),
      m.Int64Constant(0),
      m.Int64Constant(0),
  };

  const int expected_poke_pair = 2;
  const int expected_poke = 0;

  TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
               expected_poke_pair, expected_poke);
}

TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsFloat32) {
  MachineSignature::Builder builder(zone(), 0, 4);
  builder.AddParam(MachineType::Float32());
  builder.AddParam(MachineType::Float32());
  builder.AddParam(MachineType::Float32());
  builder.AddParam(MachineType::Float32());

  StreamBuilder m(this, MachineType::AnyTagged());
  OpIndex nodes[] = {
      m.Float32Constant(0.0f),
      m.Float32Constant(0.0f),
      m.Float32Constant(0.0f),
      m.Float32Constant(0.0f),
  };

  const int expected_poke_pair = 2;
  const int expected_poke = 0;

  TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
               expected_poke_pair, expected_poke);
}

TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsFloat64) {
  MachineSignature::Builder builder(zone(), 0, 4);
  builder.AddParam(MachineType::Float64());
  builder.AddParam(MachineType::Float64());
  builder.AddParam(MachineType::Float64());
  builder.AddParam(MachineType::Float64());

  StreamBuilder m(this, MachineType::AnyTagged());
  OpIndex nodes[] = {
      m.Float64Constant(0.0f),
      m.Float64Constant(0.0f),
      m.Float64Constant(0.0f),
      m.Float64Constant(0.0f),
  };

  const int expected_poke_pair = 2;
  const int expected_poke = 0;

  TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
               expected_poke_pair, expected_poke);
}

TEST_F(TurboshaftInstructionSelectorTest,
       PokePairPrepareArgumentsIntFloatMixed) {
  {
    MachineSignature::Builder builder(zone(), 0, 4);
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Float32());
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Float32());

    StreamBuilder m(this, MachineType::AnyTagged());
    OpIndex nodes[] = {
        m.Int32Constant(0),
        m.Float32Constant(0.0f),
        m.Int32Constant(0),
        m.Float32Constant(0.0f),
    };

    const int expected_poke_pair = 0;
    const int expected_poke = 4;

    TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
                 expected_poke_pair, expected_poke);
  }

  {
    MachineSignature::Builder builder(zone(), 0, 7);
    builder.AddParam(MachineType::Float32());
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Int32());
    builder.AddParam(MachineType::Float64());
    builder.AddParam(MachineType::Int64());
    builder.AddParam(MachineType::Float64());
    builder.AddParam(MachineType::Float64());

    StreamBuilder m(this, MachineType::AnyTagged());
    OpIndex nodes[] = {m.Float32Constant(0.0f), m.Int32Constant(0),
                       m.Int32Constant(0),      m.Float64Constant(0.0f),
                       m.Int64Constant(0),      m.Float64Constant(0.0f),
                       m.Float64Constant(0.0f)};

    const int expected_poke_pair = 2;

    // Note: The `+ 1` here comes from the padding Poke in
    // EmitPrepareArguments.
    const int expected_poke = 3 + 1;

    TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
                 expected_poke_pair, expected_poke);
  }
}

TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsPadding) {
  {
    // The padding slot pairs with an integer parameter.
    MachineSignature::Builder builder(zone(), 0, 1);
    builder.AddParam(MachineType::Int32());

    StreamBuilder m(this, MachineType::AnyTagged());
    OpIndex nodes[] = {m.Int32Constant(0)};

    const int expected_poke_pair = 1;
    const int expected_poke = 0;

    TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
                 expected_poke_pair, expected_poke);
  }
  {
    // A floating-point parameter cannot pair with the padding slot.
    MachineSignature::Builder builder(zone(), 0, 1);
    builder.AddParam(MachineType::Float64());

    StreamBuilder m(this, MachineType::AnyTagged());
    OpIndex nodes[] = {m.Float64Constant(0.0)};

    const int expected_poke_pair = 0;
    const int expected_poke = 1 + 1;

    TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
                 expected_poke_pair, expected_poke);
  }
}

TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsLargeClaim) {
  // A claim beyond the pre-indexed addressing range keeps kArm64Claim. The
  // call descriptor holds at most 31 parameters of each kind.
  constexpr int kIntParams = 16;
  constexpr int kFloatParams = 18;
  constexpr int kParams = kIntParams + kFloatParams;
  MachineSignature::Builder builder(zone(), 0, kParams);
  for (int i = 0; i < kIntParams; i++) {
    builder.AddParam(MachineType::Int32());
  }
  for (int i = 0; i < kFloatParams; i++) {
    builder.AddParam(MachineType::Float64());
  }

  StreamBuilder m(this, MachineType::AnyTagged());
  OpIndex nodes[kParams];
  for (int i = 0; i < kIntParams; i++) {
    nodes[i] = m.Int32Constant(i);
  }
  for (int i = kIntParams; i < kParams; i++) {
    nodes[i] = m.Float64Constant(i);
  }

  const int expected_poke_pair = kParams / 2;
  const int expected_poke = 0;

  TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
               expected_poke_pair, expected_poke, false);
}

#if V8_ENABLE_WEBASSEMBLY
TEST_F(TurboshaftInstructionSelectorTest, PokePairPrepareArgumentsSimd128) {
  MachineSignature::Builder builder(zone(), 0, 2);
  builder.AddParam(MachineType::Simd128());
  builder.AddParam(MachineType::Simd128());

  StreamBuilder m(this, MachineType::AnyTagged());
  OpIndex nodes[] = {
      m.Simd128Splat(m.Int32Constant(0), Simd128SplatOp::Kind::kI32x4),
      m.Simd128Splat(m.Int32Constant(0), Simd128SplatOp::Kind::kI32x4)};

  const int expected_poke_pair = 0;
  const int expected_poke = 2;

  // Using kArm64PokePair is not currently supported for Simd128.
  TestPokePair(&m, zone(), &builder, base::VectorOf(nodes, arraysize(nodes)),
               expected_poke_pair, expected_poke);
}

struct SIMDConstZeroCmTest {
  const bool is_zero;
  const uint8_t lane_size;
  TSBinop cm_operator;
  const ArchOpcode expected_op_left;
  const ArchOpcode expected_op_right;
  const size_t size;
};

static const SIMDConstZeroCmTest SIMDConstZeroCmTests[] = {
    {true, 8, TSBinop::kI8x16Eq, kArm64IEq, kArm64IEq, 1},
    {true, 8, TSBinop::kI8x16Ne, kArm64INe, kArm64INe, 1},
    {true, 8, TSBinop::kI8x16GeS, kArm64ILeS, kArm64IGeS, 1},
    {true, 8, TSBinop::kI8x16GtS, kArm64ILtS, kArm64IGtS, 1},
    {false, 8, TSBinop::kI8x16Eq, kArm64IEq, kArm64IEq, 2},
    {false, 8, TSBinop::kI8x16Ne, kArm64INe, kArm64INe, 2},
    {false, 8, TSBinop::kI8x16GeS, kArm64IGeS, kArm64IGeS, 2},
    {false, 8, TSBinop::kI8x16GtS, kArm64IGtS, kArm64IGtS, 2},
    {true, 16, TSBinop::kI16x8Eq, kArm64IEq, kArm64IEq, 1},
    {true, 16, TSBinop::kI16x8Ne, kArm64INe, kArm64INe, 1},
    {true, 16, TSBinop::kI16x8GeS, kArm64ILeS, kArm64IGeS, 1},
    {true, 16, TSBinop::kI16x8GtS, kArm64ILtS, kArm64IGtS, 1},
    {false, 16, TSBinop::kI16x8Eq, kArm64IEq, kArm64IEq, 2},
    {false, 16, TSBinop::kI16x8Ne, kArm64INe, kArm64INe, 2},
    {false, 16, TSBinop::kI16x8GeS, kArm64IGeS, kArm64IGeS, 2},
    {false, 16, TSBinop::kI16x8GtS, kArm64IGtS, kArm64IGtS, 2},
    {true, 32, TSBinop::kI32x4Eq, kArm64IEq, kArm64IEq, 1},
    {true, 32, TSBinop::kI32x4Ne, kArm64INe, kArm64INe, 1},
    {true, 32, TSBinop::kI32x4GeS, kArm64ILeS, kArm64IGeS, 1},
    {true, 32, TSBinop::kI32x4GtS, kArm64ILtS, kArm64IGtS, 1},
    {false, 32, TSBinop::kI32x4Eq, kArm64IEq, kArm64IEq, 2},
    {false, 32, TSBinop::kI32x4Ne, kArm64INe, kArm64INe, 2},
    {false, 32, TSBinop::kI32x4GeS, kArm64IGeS, kArm64IGeS, 2},
    {false, 32, TSBinop::kI32x4GtS, kArm64IGtS, kArm64IGtS, 2},
    {true, 64, TSBinop::kI64x2Eq, kArm64IEq, kArm64IEq, 1},
    {true, 64, TSBinop::kI64x2Ne, kArm64INe, kArm64INe, 1},
    {true, 64, TSBinop::kI64x2GeS, kArm64ILeS, kArm64IGeS, 1},
    {true, 64, TSBinop::kI64x2GtS, kArm64ILtS, kArm64IGtS, 1},
    {false, 64, TSBinop::kI64x2Eq, kArm64IEq, kArm64IEq, 2},
    {false, 64, TSBinop::kI64x2Ne, kArm64INe, kArm64INe, 2},
    {false, 64, TSBinop::kI64x2GeS, kArm64IGeS, kArm64IGeS, 2},
    {false, 64, TSBinop::kI64x2GtS, kArm64IGtS, kArm64IGtS, 2},
    {true, 64, TSBinop::kF64x2Eq, kArm64FEq, kArm64FEq, 1},
    {true, 64, TSBinop::kF64x2Ne, kArm64FNe, kArm64FNe, 1},
    {true, 64, TSBinop::kF64x2Lt, kArm64FGt, kArm64FLt, 1},
    {true, 64, TSBinop::kF64x2Le, kArm64FGe, kArm64FLe, 1},
    {false, 64, TSBinop::kF64x2Eq, kArm64FEq, kArm64FEq, 2},
    {false, 64, TSBinop::kF64x2Ne, kArm64FNe, kArm64FNe, 2},
    {false, 64, TSBinop::kF64x2Lt, kArm64FLt, kArm64FLt, 2},
    {false, 64, TSBinop::kF64x2Le, kArm64FLe, kArm64FLe, 2},
    {true, 32, TSBinop::kF32x4Eq, kArm64FEq, kArm64FEq, 1},
    {true, 32, TSBinop::kF32x4Ne, kArm64FNe, kArm64FNe, 1},
    {true, 32, TSBinop::kF32x4Lt, kArm64FGt, kArm64FLt, 1},
    {true, 32, TSBinop::kF32x4Le, kArm64FGe, kArm64FLe, 1},
    {false, 32, TSBinop::kF32x4Eq, kArm64FEq, kArm64FEq, 2},
    {false, 32, TSBinop::kF32x4Ne, kArm64FNe, kArm64FNe, 2},
    {false, 32, TSBinop::kF32x4Lt, kArm64FLt, kArm64FLt, 2},
    {false, 32, TSBinop::kF32x4Le, kArm64FLe, kArm64FLe, 2},
};

using TurboshaftInstructionSelectorSIMDConstZeroCmTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDConstZeroCmTest>;

TEST_P(TurboshaftInstructionSelectorSIMDConstZeroCmTest, ConstZero) {
  const SIMDConstZeroCmTest param = GetParam();
  uint8_t data[16] = {};
  if (!param.is_zero) data[0] = 0xff;
  // Const node on the left
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    OpIndex cnst = m.Simd128Constant(data);
    OpIndex fcm = m.Emit(param.cm_operator, cnst, m.Parameter(0));
    m.Return(fcm);
    Stream s = m.Build();
    ASSERT_EQ(param.size, s.size());
    if (param.size == 1) {
      EXPECT_EQ(param.expected_op_left, s[0]->arch_opcode());
      EXPECT_EQ(1U, s[0]->InputCount());
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(param.lane_size,
                LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    } else {
      EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
      EXPECT_EQ(param.expected_op_left, s[1]->arch_opcode());
      EXPECT_EQ(2U, s[1]->InputCount());
      EXPECT_EQ(1U, s[1]->OutputCount());
      EXPECT_EQ(param.lane_size,
                LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    }
  }
  //  Const node on the right
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    OpIndex cnst = m.Simd128Constant(data);
    OpIndex fcm = m.Emit(param.cm_operator, m.Parameter(0), cnst);
    m.Return(fcm);
    Stream s = m.Build();
    ASSERT_EQ(param.size, s.size());
    if (param.size == 1) {
      EXPECT_EQ(param.expected_op_right, s[0]->arch_opcode());
      EXPECT_EQ(1U, s[0]->InputCount());
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(param.lane_size,
                LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    } else {
      EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
      EXPECT_EQ(param.expected_op_right, s[1]->arch_opcode());
      EXPECT_EQ(2U, s[1]->InputCount());
      EXPECT_EQ(1U, s[1]->OutputCount());
      EXPECT_EQ(param.lane_size,
                LaneSizeBits(LaneSizeField::decode(s[1]->opcode())));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDConstZeroCmTest,
                         ::testing::ValuesIn(SIMDConstZeroCmTests));

struct SIMDConstAndTest {
  const uint8_t data[16];
  TSBinop simd_op;
  const ArchOpcode expected_op;
  const bool symmetrical;
  const uint8_t lane_size;
  const uint8_t shift_amount;
  const int32_t expected_imm;
  const size_t size;
};

static const SIMDConstAndTest SIMDConstAndTests[] = {
    {{0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE,
      0xFF, 0xFE, 0xFF, 0xFE},
     TSBinop::kS128And,
     kArm64S128AndNot,
     true,
     16,
     8,
     0x01,
     1},
    {{0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF, 0xFE, 0xFF,
      0xFE, 0xFF, 0xFE, 0xFF},
     TSBinop::kS128And,
     kArm64S128AndNot,
     true,
     16,
     0,
     0x01,
     1},

    {{0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE,
      0xFF, 0xFF, 0xFF, 0xFE},
     TSBinop::kS128And,
     kArm64S128AndNot,
     true,
     32,
     24,
     0x01,
     1},
    {{0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF,
      0xFF, 0xFF, 0xFE, 0xFF},
     TSBinop::kS128And,
     kArm64S128AndNot,
     true,
     32,
     16,
     0x01,
     1},
    {{0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF,
      0xFF, 0xFE, 0xFF, 0xFF},
     TSBinop::kS128And,
     kArm64S128AndNot,
     true,
     32,
     8,
     0x01,
     1},
    {{0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF,
      0xFE, 0xFF, 0xFF, 0xFF},
     TSBinop::kS128And,
     kArm64S128AndNot,
     true,
     32,
     0,
     0x01,
     1},

    {{0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE,
      0xEE, 0xEE, 0xEE, 0xEE},
     TSBinop::kS128And,
     kArm64S128And,
     true,
     0,
     0,
     0x00,
     2},

    {{0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01,
      0x00, 0x01, 0x00, 0x01},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     16,
     8,
     0x01,
     1},
    {{0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
      0x01, 0x00, 0x01, 0x00},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     16,
     0,
     0x01,
     1},

    {{0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x00, 0x00, 0x00, 0x01},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     32,
     24,
     0x01,
     1},
    {{0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00,
      0x00, 0x00, 0x01, 0x00},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     32,
     16,
     0x01,
     1},
    {{0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
      0x00, 0x01, 0x00, 0x00},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     32,
     8,
     0x01,
     1},
    {{0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     32,
     0,
     0x01,
     1},

    {{0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE,
      0xEE, 0xEE, 0xEE, 0xEE},
     TSBinop::kS128AndNot,
     kArm64S128AndNot,
     false,
     0,
     0,
     0x00,
     2},
};

using TurboshaftInstructionSelectorSIMDConstAndTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDConstAndTest>;

TEST_P(TurboshaftInstructionSelectorSIMDConstAndTest, ConstAnd) {
  const SIMDConstAndTest param = GetParam();
  // Const node on the left
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    OpIndex cnst = m.Simd128Constant(param.data);
    OpIndex op = m.Emit(param.simd_op, cnst, m.Parameter(0));
    m.Return(op);
    Stream s = m.Build();

    // Bic cannot always be applied when the immediate is on the left
    size_t expected_size = param.symmetrical ? param.size : 2;
    ASSERT_EQ(expected_size, s.size());
    if (expected_size == 1) {
      EXPECT_EQ(param.expected_op, s[0]->arch_opcode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(param.lane_size,
                LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
      EXPECT_EQ(param.shift_amount, s.ToInt32(s[0]->InputAt(2)));
      EXPECT_EQ(param.expected_imm, s.ToInt32(s[0]->InputAt(1)));
    } else {
      EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
      EXPECT_EQ(param.expected_op, s[1]->arch_opcode());
      EXPECT_EQ(2U, s[1]->InputCount());
      EXPECT_EQ(1U, s[1]->OutputCount());
    }
  }
  //  Const node on the right
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    OpIndex cnst = m.Simd128Constant(param.data);
    OpIndex op = m.Emit(param.simd_op, m.Parameter(0), cnst);
    m.Return(op);
    Stream s = m.Build();
    ASSERT_EQ(param.size, s.size());
    if (param.size == 1) {
      EXPECT_EQ(param.expected_op, s[0]->arch_opcode());
      EXPECT_EQ(3U, s[0]->InputCount());
      EXPECT_EQ(1U, s[0]->OutputCount());
      EXPECT_EQ(param.lane_size,
                LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
      EXPECT_EQ(param.shift_amount, s.ToInt32(s[0]->InputAt(2)));
      EXPECT_EQ(param.expected_imm, s.ToInt32(s[0]->InputAt(1)));
    } else {
      EXPECT_EQ(kArm64S128Const, s[0]->arch_opcode());
      EXPECT_EQ(param.expected_op, s[1]->arch_opcode());
      EXPECT_EQ(2U, s[1]->InputCount());
      EXPECT_EQ(1U, s[1]->OutputCount());
    }
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDConstAndTest,
                         ::testing::ValuesIn(SIMDConstAndTests));

TEST_F(TurboshaftInstructionSelectorTest, wasmSimdOrnTest) {
  // NOT node on the left
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex not_op = m.Emit(TSUnop::kS128Not, l);
    OpIndex or_op = m.Emit(TSBinop::kS128Or, not_op, r);
    m.Return(or_op);
    Stream s = m.Build();

    // Test that the ((not L) or R) is correctly optimized to (R orn L)
    EXPECT_EQ(kArm64S128OrNot, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(0)));
  }
  // NOT node on the right
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex not_op = m.Emit(TSUnop::kS128Not, r);
    OpIndex or_op = m.Emit(TSBinop::kS128Or, l, not_op);
    m.Return(or_op);
    Stream s = m.Build();

    // Test that the (L or (not R)) is correctly optimized to (L orn R)
    EXPECT_EQ(kArm64S128OrNot, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(1)));
  }
  // NOT node used elsewhere too (should not optimise)
  {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex not_op = m.Emit(TSUnop::kS128Not, r);
    OpIndex or_op1 = m.Emit(TSBinop::kS128Or, l, not_op);
    // Use the not_op elsewhere, blocking CanCover()
    OpIndex or_op2 = m.Emit(TSBinop::kS128Or, r, not_op);
    // Combine ops together, to one parent.
    OpIndex combining_op = m.Emit(TSBinop::kS128Or, or_op1, or_op2);
    m.Return(combining_op);
    Stream s = m.Build();

    EXPECT_EQ(4U, s.size());
    // Test that or_op1 has not been optimised.
    EXPECT_EQ(kArm64S128Or, s[1]->arch_opcode());
    EXPECT_EQ(2U, s[1]->InputCount());
    EXPECT_EQ(1U, s[1]->OutputCount());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[1]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(not_op), s.ToVreg(s[1]->InputAt(1)));
    // Test that or_op2 has not been optimised.
    EXPECT_EQ(kArm64S128Or, s[2]->arch_opcode());
    EXPECT_EQ(2U, s[2]->InputCount());
    EXPECT_EQ(1U, s[2]->OutputCount());
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[2]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(not_op), s.ToVreg(s[2]->InputAt(1)));
  }
}
// TEST SADDW, UADDW, SADDL, UADDL, and `2` variants

struct SIMDAddFamilyTest {
  const TSBinop add_opcode;
  const TSUnop convert_opcode;
  const ArchOpcode target_opcode;
  const ArchOpcode target_addl_opcode;
  const int lsf;  // ta_size
};

static const SIMDAddFamilyTest kSIMDAddFamilyTests[] = {
    // 2D tests:
    {
        // SADDW 2D
        TSBinop::kI64x2Add,
        TSUnop::kI64x2SConvertI32x4Low,
        ArchOpcode::kArm64Saddw,
        ArchOpcode::kArm64Saddl,
        64,
    },
    {
        // SADDW2 2D
        TSBinop::kI64x2Add,
        TSUnop::kI64x2SConvertI32x4High,
        ArchOpcode::kArm64Saddw2,
        ArchOpcode::kArm64Saddl2,
        64,
    },
    {
        // UADDW 2D
        TSBinop::kI64x2Add,
        TSUnop::kI64x2UConvertI32x4Low,
        ArchOpcode::kArm64Uaddw,
        ArchOpcode::kArm64Uaddl,
        64,
    },
    {
        // UADDW2 2D
        TSBinop::kI64x2Add,
        TSUnop::kI64x2UConvertI32x4High,
        ArchOpcode::kArm64Uaddw2,
        ArchOpcode::kArm64Uaddl2,
        64,
    },
    // 4S tests:
    {
        // SADDW 4S
        TSBinop::kI32x4Add,
        TSUnop::kI32x4SConvertI16x8Low,
        ArchOpcode::kArm64Saddw,
        ArchOpcode::kArm64Saddl,
        32,
    },
    {
        // SADDW2 4S
        TSBinop::kI32x4Add,
        TSUnop::kI32x4SConvertI16x8High,
        ArchOpcode::kArm64Saddw2,
        ArchOpcode::kArm64Saddl2,
        32,
    },
    {
        // UADDW 4S
        TSBinop::kI32x4Add,
        TSUnop::kI32x4UConvertI16x8Low,
        ArchOpcode::kArm64Uaddw,
        ArchOpcode::kArm64Uaddl,
        32,
    },
    {
        // UADDW2 4S
        TSBinop::kI32x4Add,
        TSUnop::kI32x4UConvertI16x8High,
        ArchOpcode::kArm64Uaddw2,
        ArchOpcode::kArm64Uaddl2,
        32,
    },
    // 8H tests:
    {
        // SADDW 2H
        TSBinop::kI16x8Add,
        TSUnop::kI16x8SConvertI8x16Low,
        ArchOpcode::kArm64Saddw,
        ArchOpcode::kArm64Saddl,
        16,
    },
    {
        // SADDW2 2H
        TSBinop::kI16x8Add,
        TSUnop::kI16x8SConvertI8x16High,
        ArchOpcode::kArm64Saddw2,
        ArchOpcode::kArm64Saddl2,
        16,
    },
    {
        // UADDW 2H
        TSBinop::kI16x8Add,
        TSUnop::kI16x8UConvertI8x16Low,
        ArchOpcode::kArm64Uaddw,
        ArchOpcode::kArm64Uaddl,
        16,
    },
    {
        // UADDW2 2H
        TSBinop::kI16x8Add,
        TSUnop::kI16x8UConvertI8x16High,
        ArchOpcode::kArm64Uaddw2,
        ArchOpcode::kArm64Uaddl2,
        16,
    },
};

using TurboshaftInstructionSelectorSIMDAddFamilyTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDAddFamilyTest>;

TEST_P(TurboshaftInstructionSelectorSIMDAddFamilyTest, wasmSimdAddFamilyTest) {
  const SIMDAddFamilyTest param = GetParam();

  {  // Convert on the left (ADDW)
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex convert_op = m.Emit(param.convert_opcode, l);
    OpIndex add_op = m.Emit(param.add_opcode, convert_op, r);
    m.Return(add_op);
    Stream s = m.Build();

    // Test that the ((Convert L) ADD R) is correctly optimized to (R ADDW L)
    EXPECT_EQ(param.target_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(1)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(0)));
    int lsf = LaneSizeBits(LaneSizeField::decode(s[0]->opcode()));
    EXPECT_EQ(param.lsf, lsf);
  }
  {  // Convert on the right (ADDW)
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex convert_op = m.Emit(param.convert_opcode, r);
    OpIndex add_op = m.Emit(param.add_opcode, l, convert_op);
    m.Return(add_op);
    Stream s = m.Build();

    // Test that the (L ADD (Convert R)) is correctly optimized to (L ADDW R)
    EXPECT_EQ(param.target_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(1)));
    int lsf = LaneSizeBits(LaneSizeField::decode(s[0]->opcode()));
    EXPECT_EQ(param.lsf, lsf);
  }
  {  // Convert on both sides (ADDL)
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex convertl_op = m.Emit(param.convert_opcode, l);
    OpIndex convertr_op = m.Emit(param.convert_opcode, r);
    OpIndex add_op = m.Emit(param.add_opcode, convertl_op, convertr_op);
    m.Return(add_op);
    Stream s = m.Build();

    // Test that the ((Convert L) ADD (Convert R)) is correctly optimized to (L
    // ADDL R)
    EXPECT_EQ(param.target_addl_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(1)));
    int lsf = LaneSizeBits(LaneSizeField::decode(s[0]->opcode()));
    EXPECT_EQ(param.lsf, lsf);
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDAddFamilyTest,
                         ::testing::ValuesIn(kSIMDAddFamilyTests));

// TEST SSUBW, USUBW, SSUBL, USUBL, and `2` variants

struct SIMDSubFamilyTest {
  const TSBinop sub_opcode;
  const TSUnop convert_opcode;
  const ArchOpcode target_opcode;
  const ArchOpcode target_sub_opcode;
  const int lsf;  // ta_size
};

static const SIMDSubFamilyTest kSIMDSubFamilyTests[] = {
    // 2D tests:
    {
        // SSUBW 2D
        TSBinop::kI64x2Sub,
        TSUnop::kI64x2SConvertI32x4Low,
        ArchOpcode::kArm64Ssubw,
        ArchOpcode::kArm64Ssubl,
        64,
    },
    {
        // SSUBW2 2D
        TSBinop::kI64x2Sub,
        TSUnop::kI64x2SConvertI32x4High,
        ArchOpcode::kArm64Ssubw2,
        ArchOpcode::kArm64Ssubl2,
        64,
    },
    {
        // USUBW 2D
        TSBinop::kI64x2Sub,
        TSUnop::kI64x2UConvertI32x4Low,
        ArchOpcode::kArm64Usubw,
        ArchOpcode::kArm64Usubl,
        64,
    },
    {
        // USUBW2 2D
        TSBinop::kI64x2Sub,
        TSUnop::kI64x2UConvertI32x4High,
        ArchOpcode::kArm64Usubw2,
        ArchOpcode::kArm64Usubl2,
        64,
    },
    // 4S tests:
    {
        // SSUBW 4S
        TSBinop::kI32x4Sub,
        TSUnop::kI32x4SConvertI16x8Low,
        ArchOpcode::kArm64Ssubw,
        ArchOpcode::kArm64Ssubl,
        32,
    },
    {
        // SSUBW2 4S
        TSBinop::kI32x4Sub,
        TSUnop::kI32x4SConvertI16x8High,
        ArchOpcode::kArm64Ssubw2,
        ArchOpcode::kArm64Ssubl2,
        32,
    },
    {
        // USUBW 4S
        TSBinop::kI32x4Sub,
        TSUnop::kI32x4UConvertI16x8Low,
        ArchOpcode::kArm64Usubw,
        ArchOpcode::kArm64Usubl,
        32,
    },
    {
        // USUBW2 4S
        TSBinop::kI32x4Sub,
        TSUnop::kI32x4UConvertI16x8High,
        ArchOpcode::kArm64Usubw2,
        ArchOpcode::kArm64Usubl2,
        32,
    },
    // 8H tests:
    {
        // SSUBW 2H
        TSBinop::kI16x8Sub,
        TSUnop::kI16x8SConvertI8x16Low,
        ArchOpcode::kArm64Ssubw,
        ArchOpcode::kArm64Ssubl,
        16,
    },
    {
        // SSUBW2 2H
        TSBinop::kI16x8Sub,
        TSUnop::kI16x8SConvertI8x16High,
        ArchOpcode::kArm64Ssubw2,
        ArchOpcode::kArm64Ssubl2,
        16,
    },
    {
        // USUBW 2H
        TSBinop::kI16x8Sub,
        TSUnop::kI16x8UConvertI8x16Low,
        ArchOpcode::kArm64Usubw,
        ArchOpcode::kArm64Usubl,
        16,
    },
    {
        // USUBW2 2H
        TSBinop::kI16x8Sub,
        TSUnop::kI16x8UConvertI8x16High,
        ArchOpcode::kArm64Usubw2,
        ArchOpcode::kArm64Usubl2,
        16,
    },
};

using TurboshaftInstructionSelectorSIMDSubFamilyTest =
    TurboshaftInstructionSelectorTestWithParam<SIMDSubFamilyTest>;

TEST_P(TurboshaftInstructionSelectorSIMDSubFamilyTest, wasmSimdSubFamilyTest) {
  const SIMDSubFamilyTest param = GetParam();

  {  // Convert on the right (SUBW)
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex convert_op = m.Emit(param.convert_opcode, r);
    OpIndex sub_op = m.Emit(param.sub_opcode, l, convert_op);
    m.Return(sub_op);
    Stream s = m.Build();

    // Test that the (L SUB (Convert R)) is correctly optimized to (L SUBW R)
    EXPECT_EQ(param.target_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(1)));
    int lsf = LaneSizeBits(LaneSizeField::decode(s[0]->opcode()));
    EXPECT_EQ(param.lsf, lsf);
  }
  {  // Convert on both sides (SUBL)
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128(),
                    MachineType::Simd128());
    V<Simd128> l = m.Parameter(0);
    V<Simd128> r = m.Parameter(1);
    OpIndex convertl_op = m.Emit(param.convert_opcode, l);
    OpIndex convertr_op = m.Emit(param.convert_opcode, r);
    OpIndex sub_op = m.Emit(param.sub_opcode, convertl_op, convertr_op);
    m.Return(sub_op);
    Stream s = m.Build();

    // Test that the ((Convert L) SUB (Convert R)) is correctly optimized to
    // (L SUBL R)
    EXPECT_EQ(param.target_sub_opcode, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(1U, s[0]->OutputCount());
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(s.ToVreg(l), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(r), s.ToVreg(s[0]->InputAt(1)));
    int lsf = LaneSizeBits(LaneSizeField::decode(s[0]->opcode()));
    EXPECT_EQ(param.lsf, lsf);
  }
}

TEST_F(TurboshaftInstructionSelectorTest, SimdShiftToAdd) {
  for (int shift : {1, 8 + 1}) {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    m.Return(m.I8x16Shl(m.Parameter(0), m.Int32Constant(shift)));
    Stream s = m.Build();
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAdd, s[0]->arch_opcode());
    EXPECT_EQ(8, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  }
  for (int shift : {1, 16 + 1}) {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    m.Return(m.I16x8Shl(m.Parameter(0), m.Int32Constant(shift)));
    Stream s = m.Build();
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAdd, s[0]->arch_opcode());
    EXPECT_EQ(16, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  }
  for (int shift : {1, 32 + 1}) {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    m.Return(m.I32x4Shl(m.Parameter(0), m.Int32Constant(shift)));
    Stream s = m.Build();
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAdd, s[0]->arch_opcode());
    EXPECT_EQ(32, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  }
  for (int shift : {1, 64 + 1}) {
    StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
    m.Return(m.I64x2Shl(m.Parameter(0), m.Int32Constant(shift)));
    Stream s = m.Build();
    EXPECT_EQ(1U, s.size());
    EXPECT_EQ(kArm64IAdd, s[0]->arch_opcode());
    EXPECT_EQ(64, LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(s.ToVreg(m.Parameter(0)), s.ToVreg(s[0]->InputAt(1)));
  }
}

namespace {

struct SIMDShiftLeftLongTest {
  const TSUnop extension;
  const TSBinop shift;
  const ArchOpcode regular_opcode;
  const ArchOpcode full_width_opcode;
  const int lane_bits;
};

#define SIMD_SHIFT_LEFT_LONG_TESTS(Dst, Src, LaneBits)                        \
  {TSUnop::k##Dst##SConvert##Src##Low, TSBinop::k##Dst##Shl, kArm64Sshll,     \
   kArm64IShll, LaneBits},                                                    \
      {TSUnop::k##Dst##SConvert##Src##High, TSBinop::k##Dst##Shl,             \
       kArm64Sshll2, kArm64IShll2, LaneBits},                                 \
      {TSUnop::k##Dst##UConvert##Src##Low, TSBinop::k##Dst##Shl, kArm64Ushll, \
       kArm64IShll, LaneBits},                                                \
  {                                                                           \
    TSUnop::k##Dst##UConvert##Src##High, TSBinop::k##Dst##Shl, kArm64Ushll2,  \
        kArm64IShll2, LaneBits                                                \
  }

const SIMDShiftLeftLongTest kSIMDShiftLeftLongTests[] = {
    SIMD_SHIFT_LEFT_LONG_TESTS(I16x8, I8x16, 16),
    SIMD_SHIFT_LEFT_LONG_TESTS(I32x4, I16x8, 32),
    SIMD_SHIFT_LEFT_LONG_TESTS(I64x2, I32x4, 64),
};

#undef SIMD_SHIFT_LEFT_LONG_TESTS

}  // namespace

TEST_F(TurboshaftInstructionSelectorTest, SimdShiftLeftLong) {
  for (const SIMDShiftLeftLongTest& test : kSIMDShiftLeftLongTests) {
    const int source_lane_bits = test.lane_bits / 2;
    TRACED_FORRANGE(int, shift_amount, 1, source_lane_bits) {
      StreamBuilder m(this, MachineType::Simd128(), MachineType::Simd128());
      const V<Simd128> input = m.Parameter(0);
      const OpIndex extension = m.Emit(test.extension, input);
      const OpIndex result =
          m.Emit(test.shift, extension, m.Int32Constant(shift_amount));
      m.Return(result);
      const Stream s = m.Build();

      if (shift_amount == source_lane_bits) {
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(test.full_width_opcode, s[0]->arch_opcode());
        EXPECT_EQ(test.lane_bits,
                  LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
        EXPECT_EQ(1U, s[0]->InputCount());
        ASSERT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[0]->InputAt(0)));
        EXPECT_EQ(s.ToVreg(result), s.ToVreg(s[0]->Output()));
      } else {
        ASSERT_EQ(1U, s.size());
        EXPECT_EQ(test.regular_opcode, s[0]->arch_opcode());
        EXPECT_EQ(test.lane_bits,
                  LaneSizeBits(LaneSizeField::decode(s[0]->opcode())));
        EXPECT_EQ(2U, s[0]->InputCount());
        ASSERT_EQ(1U, s[0]->OutputCount());
        EXPECT_EQ(s.ToVreg(input), s.ToVreg(s[0]->InputAt(0)));
        EXPECT_EQ(s.ToVreg(result), s.ToVreg(s[0]->Output()));
        EXPECT_EQ(shift_amount, s.ToInt32(s[0]->InputAt(1)));
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorSIMDSubFamilyTest,
                         ::testing::ValuesIn(kSIMDSubFamilyTests));

#endif  // V8_ENABLE_WEBASSEMBLY

TEST_F(TurboshaftInstructionSelectorTest, MaxMin) {
  if (!CpuFeatures::IsSupported(CSSC)) {
    return;
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word32CMove(m.Int32GreaterThan(p0, p1), p0, p1));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Smax32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word64CMove(m.Int64GreaterThanOrEqual(p0, p1), p1, p0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Smin64, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word32CMove(m.Int32LessThan(p1, p0), p1, p0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Smin32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word64CMove(m.Int64LessThanOrEqual(p1, p0), p0, p1));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Smax64, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word32CMove(m.Uint32GreaterThanOrEqual(p0, p1), p1, p0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Umin32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word64CMove(m.Uint64GreaterThan(p0, p1), p0, p1));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Umax64, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32(),
                    MachineType::Int32());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word32CMove(m.Uint32LessThanOrEqual(p1, p0), p0, p1));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Umax32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64(),
                    MachineType::Int64());
    const OpIndex p0 = m.Parameter(0);
    const OpIndex p1 = m.Parameter(1);

    m.Return(m.Word64CMove(m.Uint64LessThan(p1, p0), p1, p0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Umin64, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_TRUE((s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p0) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p1)) ||
                (s.ToVreg(s[0]->InputAt(0)) == s.ToVreg(p1) &&
                 s.ToVreg(s[0]->InputAt(1)) == s.ToVreg(p0)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    const int32_t c = -1;
    const OpIndex c0 = m.Int32Constant(c);
    const OpIndex p0 = m.Parameter(0);

    m.Return(m.Word32CMove(m.Int32GreaterThan(p0, c0), p0, c0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Smax32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    const int64_t c = 0;
    const OpIndex c0 = m.Int64Constant(c);
    const OpIndex p0 = m.Parameter(0);

    m.Return(m.Word64CMove(m.Int64LessThanOrEqual(p0, c0), c0, p0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Smax64, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
    const int32_t c = 13;
    const OpIndex c0 = m.Int32Constant(c);
    const OpIndex p0 = m.Parameter(0);

    m.Return(m.Word32CMove(m.Uint32GreaterThanOrEqual(c0, p0), p0, c0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Umin32, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, s.ToInt32(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }

  {
    StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
    const int64_t c = 42;
    const OpIndex c0 = m.Int64Constant(c);
    const OpIndex p0 = m.Parameter(0);

    m.Return(m.Word64CMove(m.Uint64LessThan(c0, p0), c0, p0));

    Stream s = m.Build();

    ASSERT_EQ(1U, s.size());
    EXPECT_EQ(kArm64Umin64, s[0]->arch_opcode());
    EXPECT_EQ(2U, s[0]->InputCount());
    EXPECT_EQ(s.ToVreg(p0), s.ToVreg(s[0]->InputAt(0)));
    EXPECT_EQ(InstructionOperand::IMMEDIATE, s[0]->InputAt(1)->kind());
    EXPECT_EQ(c, s.ToInt64(s[0]->InputAt(1)));
    EXPECT_EQ(1U, s[0]->OutputCount());
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64AndWithWord64Shl) {
  // Test And(Lsl(x, shift), mask) -> UBFIZ
  TRACED_FORRANGE(int32_t, shift, 1, 63) {
    TRACED_FORRANGE(int32_t, width, 1, 64 - shift) {
      uint64_t msk = ((uint64_t{1} << width) - 1) << shift;
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
      m.Return(m.Word64BitwiseAnd(
          m.Word64ShiftLeft(m.Parameter(0), m.Int32Constant(shift)),
          m.Int64Constant(msk)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      if (width + shift == 64) {
        EXPECT_EQ(kArm64Lsl, s[0]->arch_opcode());
        ASSERT_EQ(2U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
      } else {
        EXPECT_EQ(kArm64Ubfiz, s[0]->arch_opcode());
        ASSERT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
        EXPECT_EQ(width, s.ToInt32(s[0]->InputAt(2)));
      }
    }
  }
}

TEST_F(TurboshaftInstructionSelectorTest, Word64ShiftLeftWithWord64And) {
  // Test Lsl(And(x, mask), shift) -> UBFIZ
  TRACED_FORRANGE(int32_t, shift, 1, 63) {
    TRACED_FORRANGE(int32_t, width, 1, 64 - shift) {
      uint64_t msk = (uint64_t{1} << width) - 1;
      StreamBuilder m(this, MachineType::Int64(), MachineType::Int64());
      m.Return(m.Word64ShiftLeft(
          m.Word64BitwiseAnd(m.Parameter(0), m.Int64Constant(msk)),
          m.Int32Constant(shift)));
      Stream s = m.Build();
      ASSERT_EQ(1U, s.size());
      if (width + shift == 64) {
        EXPECT_EQ(kArm64Lsl, s[0]->arch_opcode());
        ASSERT_EQ(2U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
      } else {
        EXPECT_EQ(kArm64Ubfiz, s[0]->arch_opcode());
        ASSERT_EQ(3U, s[0]->InputCount());
        EXPECT_EQ(shift, s.ToInt32(s[0]->InputAt(1)));
        EXPECT_EQ(width, s.ToInt32(s[0]->InputAt(2)));
      }
    }
  }
}

struct AddOrSub128 {
  Word64AddSub128BinopOp::Kind kind;
  ArchOpcode expected;
};

std::ostream& operator<<(std::ostream& os, const AddOrSub128& op) {
  return os << (op.kind == Word64AddSub128BinopOp::Kind::kAdd ? "Add" : "Sub");
}

using TurboshaftInstructionSelectorAddSub128Test =
    TurboshaftInstructionSelectorTestWithParam<AddOrSub128>;

const AddOrSub128 kAddOrSub128[] = {
    {Word64AddSub128BinopOp::Kind::kAdd, kArm64Add128},
    {Word64AddSub128BinopOp::Kind::kSub, kArm64Sub128},
};

TEST_P(TurboshaftInstructionSelectorAddSub128Test, Word64AddSub128) {
  const AddOrSub128 param = GetParam();
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Uint64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Word64> p2 = m.Parameter<Word64>(2);
  V<Word64> p3 = m.Parameter<Word64>(3);
  V<Word64Pair> res = m.Word64AddSub128Binop(p0, p1, p2, p3, param.kind);
  OpIndex low = m.Projection(res, 0);
  OpIndex high = m.Projection(res, 1);
  m.Return(m.Word64Add(low, high));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(param.expected, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
  ASSERT_EQ(4U, s[0]->InputCount());
  ASSERT_EQ(2U, s[0]->OutputCount());
}

INSTANTIATE_TEST_SUITE_P(TurboshaftInstructionSelectorTest,
                         TurboshaftInstructionSelectorAddSub128Test,
                         ::testing::ValuesIn(kAddOrSub128));

TEST_F(TurboshaftInstructionSelectorTest, Word32EqualWithReadOnlyRoot) {
  if (!V8_STATIC_ROOTS_BOOL &&
      (!COMPRESS_POINTERS_BOOL || isolate()->bootstrapper())) {
    return;
  }

  StreamBuilder m(this, MachineType::Int32(), MachineType::AnyTagged());
  Handle<HeapObject> undefined_value = isolate()->factory()->undefined_value();

  OpIndex param = m.Parameter(0);
  OpIndex heap_constant = m.HeapConstant(undefined_value);
  OpIndex eq = m.Word32Equal(param, heap_constant);

  m.Return(eq);
  Stream s = m.Build();

  ASSERT_EQ(1u, s.size());
  EXPECT_EQ(kArm64Cmp32, s[0]->arch_opcode());
  ASSERT_EQ(2u, s[0]->InputCount());
  EXPECT_TRUE(s[0]->InputAt(1)->IsImmediate());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64Add3) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Uint64(), MachineType::Uint64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Word64> p2 = m.Parameter<Word64>(2);
  V<Word64Pair> res = m.Word64Add3(p0, p1, p2);
  OpIndex low = m.Projection(res, 0);
  OpIndex high = m.Projection(res, 1);
  m.Return(m.Word64Add(low, high));
  Stream s = m.Build();
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArm64Add64_3, s[0]->arch_opcode());
  EXPECT_EQ(kArm64Add, s[1]->arch_opcode());
  ASSERT_EQ(3U, s[0]->InputCount());
  ASSERT_EQ(2U, s[0]->OutputCount());
}

TEST_F(TurboshaftInstructionSelectorTest, Word64Add3UnusedHigh) {
  StreamBuilder m(this, MachineType::Uint64(), MachineType::Uint64(),
                  MachineType::Uint64(), MachineType::Uint64());
  V<Word64> p0 = m.Parameter<Word64>(0);
  V<Word64> p1 = m.Parameter<Word64>(1);
  V<Word64> p2 = m.Parameter<Word64>(2);
  V<Word64Pair> res = m.Word64Add3(p0, p1, p2);
  OpIndex low = m.Projection(res, 0);
  m.Return(low);
  Stream s = m.Build();
  ASSERT_EQ(1U, s.size());
  EXPECT_EQ(kArm64Add64_3, s[0]->arch_opcode());
  ASSERT_EQ(3U, s[0]->InputCount());
  ASSERT_EQ(1U, s[0]->OutputCount());
}

#if V8_ENABLE_WEBASSEMBLY && V8_ENABLE_SANDBOX
TEST_F(TurboshaftInstructionSelectorTest,
       WasmTaggedReturnDecompressionAndCallBufferReuse) {
  // 4 tagged returns (2 in GP registers, 2 in caller frame stack slots).
  constexpr wasm::ValueType kMultiRetTypes[] = {
      wasm::kWasmExternRef, wasm::kWasmExternRef, wasm::kWasmExternRef,
      wasm::kWasmExternRef};
  wasm::FunctionSig multi_ret_sig(4, 0, kMultiRetTypes);
  constexpr wasm::ValueType kI32RetTypes[] = {wasm::kWasmI32};
  wasm::FunctionSig i32_ret_sig(1, 0, kI32RetTypes);

  StreamBuilder m(this, GetWasmCallDescriptor(zone(), &multi_ret_sig));
  OpIndex instance = m.Parameter(0);
  OpIndex callee = m.RelocatableWasmBuiltinCallTarget(Builtin::kWasmTrap);

  const TSCallDescriptor* multi_desc =
      TSCallDescriptor::Create(GetWasmCallDescriptor(zone(), &multi_ret_sig),
                               CanThrow{true}, LazyDeoptOnThrow{false}, zone());
  const TSCallDescriptor* i32_desc =
      TSCallDescriptor::Create(GetWasmCallDescriptor(zone(), &i32_ret_sig),
                               CanThrow{true}, LazyDeoptOnThrow{false}, zone());

  // Earlier call in the same block returning i32. Because InstructionSelector
  // visits operations bottom-up, this call is selected *after* `call1`,
  // ensuring CallBuffer::InitializeFor clears `outputs_to_decompress`.
  m.Call(callee, {instance}, i32_desc);

  // Later call: mixed Tagged() and Compressed() projections across register
  // and stack return slots (simulating DecompressionOptimization marking
  // projections 1 and 3 as Compressed).
  OpIndex call1 = m.Call(callee, {instance}, multi_desc);
  OpIndex r0 = m.Projection(call1, 0);
  OpIndex r1 = m.Projection(call1, 1);
  OpIndex r2 = m.Projection(call1, 2);
  OpIndex r3 = m.Projection(call1, 3);
  m.output_graph().Get(r1).Cast<ProjectionOp>().rep =
      RegisterRepresentation::Compressed();
  m.output_graph().Get(r3).Cast<ProjectionOp>().rep =
      RegisterRepresentation::Compressed();

  m.Return(m.Word32Constant(0), base::VectorOf({r0, r1, r2, r3}));
  Stream s = m.Build(kAllExceptNopInstructions);

  ASSERT_EQ(9U, s.size());
  EXPECT_EQ(kArchCallWasmFunction, s[0]->arch_opcode());
  EXPECT_EQ(kArchCallWasmFunction, s[1]->arch_opcode());
  EXPECT_EQ(kArm64LdrDecompressTagged, s[2]->arch_opcode());
  EXPECT_EQ(kArm64Mov32, s[3]->arch_opcode());
  EXPECT_EQ(kArm64Peek, s[4]->arch_opcode());
  EXPECT_EQ(kArm64LdrDecompressTagged, s[5]->arch_opcode());
  EXPECT_EQ(kArm64Peek, s[6]->arch_opcode());
  EXPECT_EQ(kArm64Mov32, s[7]->arch_opcode());
  EXPECT_EQ(kArchRet, s[8]->arch_opcode());
}
#endif  // V8_ENABLE_WEBASSEMBLY && V8_ENABLE_SANDBOX

}  // namespace v8::internal::compiler::turboshaft
