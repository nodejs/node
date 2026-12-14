// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <optional>

#include "src/base/bits.h"
#include "src/base/logging.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/machine-type.h"
#include "src/common/globals.h"
#include "src/compiler/backend/instruction-codes.h"
#include "src/compiler/backend/instruction-selector-impl.h"
#include "src/compiler/backend/instruction-selector.h"
#include "src/compiler/machine-operator.h"
#include "src/compiler/turboshaft/operation-matcher.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/flags/flags.h"

namespace v8 {
namespace internal {
namespace compiler {

using namespace turboshaft;  // NOLINT(build/namespaces)

enum ImmediateMode {
  kArithmeticImm,  // 12 bit unsigned immediate shifted left 0 or 12 bits
  kShift32Imm,     // 0 - 31
  kShift64Imm,     // 0 - 63
  kLogical32Imm,
  kLogical64Imm,
  kLoadStoreImm8,  // signed 8 bit or 12 bit unsigned scaled by access size
  kLoadStoreImm16,
  kLoadStoreImm32,
  kLoadStoreImm64,
  kLoadStoreImm128,
  kConditionalCompareImm,
  kImm8,   // signed 8-bit immediate
  kUImm8,  // unsigned 8-bit immediate
  kNoImmediate
};

// Adds Arm64-specific methods for generating operands.
class Arm64OperandGenerator final : public OperandGenerator {
 public:
  explicit Arm64OperandGenerator(InstructionSelector* selector)
      : OperandGenerator(selector) {}

  InstructionOperand UseOperand(OpIndex node, ImmediateMode mode) {
    if (CanBeImmediate(node, mode)) {
      return UseImmediate(node);
    }
    return UseRegister(node);
  }

  InstructionOperand UseUniqueOperand(OpIndex node, ImmediateMode mode) {
    if (CanBeImmediate(node, mode)) {
      return UseImmediate(node);
    }
    return UseUniqueRegister(node);
  }

  bool IsImmediateZero(OpIndex node) {
    if (const ConstantOp* constant =
            selector()->Get(node).TryCast<ConstantOp>()) {
      if (constant->IsRelocatable()) return false;
      if (constant->IsIntegral() && constant->integral() == 0) return true;
      if (constant->kind == ConstantOp::Kind::kSmi) {
        return constant->smi().value() == 0;
      }
      if (constant->kind == ConstantOp::Kind::kFloat32) {
        return constant->float32().get_bits() == 0;
      }
      if (constant->kind == ConstantOp::Kind::kFloat64) {
        return constant->float64().get_bits() == 0;
      }
    }
    return false;
  }

  // Use the zero register if the node has the immediate value zero, otherwise
  // assign a register.
  InstructionOperand UseRegisterOrImmediateZero(OpIndex node) {
    if (IsImmediateZero(node)) {
      return UseImmediate(node);
    }
    return UseRegister(node);
  }

  // Use the zero register if the node has the immediate value zero, otherwise
  // assign a register, keeping it alive for the whole sequence of continuation
  // instructions.
  InstructionOperand UseRegisterAtEndOrImmediateZero(OpIndex node) {
    if (IsImmediateZero(node)) {
      return UseImmediate(node);
    }
    return this->UseRegisterAtEnd(node);
  }

  // Use the provided node if it has the required value, or create a
  // TempImmediate otherwise.
  InstructionOperand UseImmediateOrTemp(OpIndex node, int32_t value) {
    if (selector()->Get(node).Cast<ConstantOp>().signed_integral() == value) {
      return UseImmediate(node);
    }
    return TempImmediate(value);
  }

  bool IsIntegerConstant(OpIndex node) const {
    int64_t unused;
    return selector()->MatchSignedIntegralConstant(node, &unused);
  }

  std::optional<int64_t> GetOptionalIntegerConstant(OpIndex operation) {
    if (int64_t constant; MatchSignedIntegralConstant(operation, &constant)) {
      return constant;
    }
    return std::nullopt;
  }

  bool CanBeImmediate(OpIndex node, ImmediateMode mode) {
    const ConstantOp* constant = selector()->Get(node).TryCast<ConstantOp>();
    if (!constant) return false;
    if (constant->kind == ConstantOp::Kind::kCompressedHeapObject) {
      if (!COMPRESS_POINTERS_BOOL) return false;
      // For builtin code we need static roots
      if (selector()->isolate()->bootstrapper() && !V8_STATIC_ROOTS_BOOL) {
        return false;
      }
      const RootsTable& roots_table = selector()->isolate()->roots_table();
      RootIndex root_index;
      Handle<HeapObject> value = constant->handle();
      if (roots_table.IsRootHandle(value, &root_index)) {
        if (!RootsTable::IsReadOnly(root_index)) return false;
        return CanBeImmediate(MacroAssemblerBase::ReadOnlyRootPtr(
                                  root_index, selector()->isolate()),
                              mode);
      }
      return false;
    }

    int64_t value;
    return selector()->MatchSignedIntegralConstant(node, &value) &&
           CanBeImmediate(value, mode);
  }

  bool CanBeImmediate(int64_t value, ImmediateMode mode) {
    unsigned ignored;
    switch (mode) {
      case kLogical32Imm:
        // TODO(dcarney): some unencodable values can be handled by
        // switching instructions.
        return internal::Assembler::IsImmLogical(
            static_cast<uint32_t>(value), 32, &ignored, &ignored, &ignored);
      case kLogical64Imm:
        return internal::Assembler::IsImmLogical(
            static_cast<uint64_t>(value), 64, &ignored, &ignored, &ignored);
      case kArithmeticImm:
        return internal::Assembler::IsImmAddSub(value);
      case kLoadStoreImm8:
        return IsLoadStoreImmediate(value, 0);
      case kLoadStoreImm16:
        return IsLoadStoreImmediate(value, 1);
      case kLoadStoreImm32:
        return IsLoadStoreImmediate(value, 2);
      case kLoadStoreImm64:
        return IsLoadStoreImmediate(value, 3);
      case kLoadStoreImm128:
        return IsLoadStoreImmediate(value, 4);
      case kNoImmediate:
        return false;
      case kConditionalCompareImm:
        return internal::Assembler::IsImmConditionalCompare(value);
      case kShift32Imm:  // Fall through.
      case kShift64Imm:
        // Shift operations only observe the bottom 5 or 6 bits of the value.
        // All possible shifts can be encoded by discarding bits which have no
        // effect.
        return true;
      case kImm8:
        return is_int8(value);
      case kUImm8:
        return is_uint8(value);
    }
    UNREACHABLE();
  }

  bool CanBeLoadStoreShiftImmediate(OpIndex node, MemoryRepresentation rep) {
    if (uint64_t constant;
        selector()->MatchUnsignedIntegralConstant(node, &constant) &&
        constant == static_cast<uint64_t>(rep.SizeInBytesLog2())) {
      return true;
    }
    return false;
  }

 private:
  bool IsLoadStoreImmediate(int64_t value, unsigned size) {
    return internal::Assembler::IsImmLSScaled(value, size) ||
           internal::Assembler::IsImmLSUnscaled(value);
  }
};

namespace {

void VisitRR(InstructionSelector* selector, ArchOpcode opcode, OpIndex node) {
  Arm64OperandGenerator g(selector);
  const Operation& op = selector->Get(node);
  DCHECK_EQ(op.input_count, 1);
  selector->Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input(0)));
}

void VisitRRR(InstructionSelector* selector, InstructionCode opcode,
              OpIndex node) {
  Arm64OperandGenerator g(selector);
  const Operation& op = selector->Get(node);
  DCHECK_EQ(op.input_count, 2);
  selector->Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input(0)),
                 g.UseRegister(op.input(1)));
}

#if V8_ENABLE_SIMD128
void VisitRR(InstructionSelector* selector, InstructionCode opcode,
             OpIndex node) {
  Arm64OperandGenerator g(selector);
  const Operation& op = selector->Get(node);
  DCHECK_EQ(op.input_count, 1);
  selector->Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input(0)));
}

void VisitRRI(InstructionSelector* selector, InstructionCode opcode,
              OpIndex node) {
  Arm64OperandGenerator g(selector);
  const Simd128ExtractLaneOp& op = selector->Cast<Simd128ExtractLaneOp>(node);
  if (op.lane == 0 && (op.kind == Simd128ExtractLaneOp::Kind::kF32x4 ||
                       op.kind == Simd128ExtractLaneOp::Kind::kF64x2)) {
    // Lane 0 of a Neon register is aliased by scalar S and D registers.
    if (selector->CanCover(node, op.input())) {
      selector->Emit(kArchNop, g.DefineSameAsFirst(node),
                     g.UseRegister(op.input()));
    } else if (op.kind == Simd128ExtractLaneOp::Kind::kF32x4) {
      selector->Emit(kArm64Float32Move, g.DefineAsRegister(node),
                     g.UseRegister(op.input()));
    } else {
      selector->Emit(kArm64Float64Move, g.DefineAsRegister(node),
                     g.UseRegister(op.input()));
    }
  } else {
    selector->Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input()),
                   g.UseImmediate(op.lane));
  }
}

bool TryEmitShiftLeftLong(InstructionSelector* selector, OpIndex node,
                          const Simd128ShiftOp& shift_op, LaneSize lane_size,
                          int shift_amount) {
  using Kind = Simd128UnaryOp::Kind;

  if (auto* extension = selector->TryCast<Simd128UnaryOp>(shift_op.input())) {
    const Kind kind = extension->kind;
    const int source_lane_bits = LaneSizeBits(lane_size) / 2;
    if (shift_amount <= source_lane_bits &&
        ElementSizeInBits(Simd128UnaryOp::InputElementRep(kind)) ==
            source_lane_bits &&
        selector->CanCover(node, shift_op.input())) {
      const bool is_full_width_shift = shift_amount == source_lane_bits;
      ArchOpcode opcode;
      if (is_full_width_shift) {
        switch (kind) {
          case Kind::kI16x8SConvertI8x16Low:
          case Kind::kI32x4SConvertI16x8Low:
          case Kind::kI64x2SConvertI32x4Low:
          case Kind::kI16x8UConvertI8x16Low:
          case Kind::kI32x4UConvertI16x8Low:
          case Kind::kI64x2UConvertI32x4Low:
            opcode = kArm64IShll;
            break;
          case Kind::kI16x8SConvertI8x16High:
          case Kind::kI32x4SConvertI16x8High:
          case Kind::kI64x2SConvertI32x4High:
          case Kind::kI16x8UConvertI8x16High:
          case Kind::kI32x4UConvertI16x8High:
          case Kind::kI64x2UConvertI32x4High:
            opcode = kArm64IShll2;
            break;
          default:
            return false;
        }
      } else {
        switch (kind) {
          case Kind::kI16x8SConvertI8x16Low:
          case Kind::kI32x4SConvertI16x8Low:
          case Kind::kI64x2SConvertI32x4Low:
            opcode = kArm64Sshll;
            break;
          case Kind::kI16x8SConvertI8x16High:
          case Kind::kI32x4SConvertI16x8High:
          case Kind::kI64x2SConvertI32x4High:
            opcode = kArm64Sshll2;
            break;
          case Kind::kI16x8UConvertI8x16Low:
          case Kind::kI32x4UConvertI16x8Low:
          case Kind::kI64x2UConvertI32x4Low:
            opcode = kArm64Ushll;
            break;
          case Kind::kI16x8UConvertI8x16High:
          case Kind::kI32x4UConvertI16x8High:
          case Kind::kI64x2UConvertI32x4High:
            opcode = kArm64Ushll2;
            break;
          default:
            return false;
        }
      }

      Arm64OperandGenerator g(selector);
      const InstructionCode code = opcode | LaneSizeField::encode(lane_size);
      if (is_full_width_shift) {
        selector->Emit(code, g.DefineAsRegister(node),
                       g.UseRegister(extension->input()));
      } else {
        selector->Emit(code, g.DefineAsRegister(node),
                       g.UseRegister(extension->input()),
                       g.UseImmediate(shift_amount));
      }
      return true;
    }
  }
  return false;
}

// If shift value is an immediate, we can call Shl, taking the shift
// value modulo 2^width. Otherwise, emit code to perform the modulus
// operation, and call Sshl.
void VisitSimdShl(InstructionSelector* selector, OpIndex node,
                  LaneSize lane_size) {
  Arm64OperandGenerator g(selector);
  const Simd128ShiftOp& op = selector->Cast<Simd128ShiftOp>(node);
  int64_t constant;
  if (selector->MatchSignedIntegralConstant(op.shift(), &constant)) {
    const int amount =
        static_cast<int>(constant & (LaneSizeBits(lane_size) - 1));
    if (amount == 0) {
      selector->EmitIdentity(node);
      return;
    }
    if (TryEmitShiftLeftLong(selector, node, op, lane_size, amount)) {
      return;
    }
    if (amount == 1) {
      selector->Emit(kArm64IAdd | LaneSizeField::encode(lane_size),
                     g.DefineAsRegister(node), g.UseRegister(op.input()),
                     g.UseRegister(op.input()));
    } else {
      selector->Emit(kArm64IShl | LaneSizeField::encode(lane_size),
                     g.DefineAsRegister(node), g.UseRegister(op.input()),
                     g.TempImmediate(amount));
    }
  } else {
    InstructionOperand tempAnd = g.TempRegister();
    selector->Emit(kArm64And32, tempAnd, g.UseRegister(op.shift()),
                   g.TempImmediate(LaneSizeBits(lane_size) - 1));
    InstructionOperand tempDup = g.TempSimd128Register();
    selector->Emit(kArm64ISplat | LaneSizeField::encode(lane_size), tempDup,
                   tempAnd);
    selector->Emit(kArm64SShl | LaneSizeField::encode(lane_size),
                   g.DefineAsRegister(node), g.UseRegister(op.input()),
                   tempDup);
  }
}

// If shift value is an immediate, we can call Sshr, taking the shift
// value modulo 2^width. Otherwise, emit code to perform the modulus
// operation, and call Sshl, passing in the negative shift value (treated
// as right shift).
void VisitSimdShrS(InstructionSelector* selector, OpIndex node,
                   LaneSize lane_size) {
  Arm64OperandGenerator g(selector);
  const Simd128ShiftOp& op = selector->Cast<Simd128ShiftOp>(node);
  int64_t constant;
  if (selector->MatchSignedIntegralConstant(op.shift(), &constant)) {
    const int amount =
        static_cast<int>(constant & (LaneSizeBits(lane_size) - 1));
    if (amount == 0) {
      selector->EmitIdentity(node);
    } else if (amount == LaneSizeBits(lane_size) - 1) {
      selector->Emit(kArm64ILtS | LaneSizeField::encode(lane_size),
                     g.DefineAsRegister(node), g.UseRegister(op.input()));
    } else {
      selector->Emit(kArm64IShrS | LaneSizeField::encode(lane_size),
                     g.DefineAsRegister(node), g.UseRegister(op.input()),
                     g.TempImmediate(amount));
    }
  } else {
    InstructionOperand tempAnd = g.TempRegister();
    selector->Emit(kArm64And32, tempAnd, g.UseRegister(op.shift()),
                   g.TempImmediate(LaneSizeBits(lane_size) - 1));
    InstructionOperand tempDup = g.TempSimd128Register();
    selector->Emit(kArm64ISplat | LaneSizeField::encode(lane_size), tempDup,
                   tempAnd);
    InstructionOperand tempNeg = g.TempSimd128Register();
    selector->Emit(kArm64INeg | LaneSizeField::encode(lane_size), tempNeg,
                   tempDup);
    selector->Emit(kArm64SShl | LaneSizeField::encode(lane_size),
                   g.DefineAsRegister(node), g.UseRegister(op.input()),
                   tempNeg);
  }
}

// If shift value is an immediate, we can call Ushr, taking the shift
// value modulo 2^width. Otherwise, emit code to perform the modulus
// operation, and call Ushl, passing in the negative shift value (treated
// as right shift).
void VisitSimdShrU(InstructionSelector* selector, OpIndex node,
                   LaneSize lane_size) {
  Arm64OperandGenerator g(selector);
  const Simd128ShiftOp& op = selector->Cast<Simd128ShiftOp>(node);
  int64_t constant;
  if (selector->MatchSignedIntegralConstant(op.shift(), &constant)) {
    const int amount =
        static_cast<int>(constant & (LaneSizeBits(lane_size) - 1));
    if (amount == 0) {
      selector->EmitIdentity(node);
    } else {
      selector->Emit(kArm64IShrU | LaneSizeField::encode(lane_size),
                     g.DefineAsRegister(node), g.UseRegister(op.input()),
                     g.TempImmediate(amount));
    }
  } else {
    InstructionOperand tempAnd = g.TempRegister();
    selector->Emit(kArm64And32, tempAnd, g.UseRegister(op.shift()),
                   g.TempImmediate(LaneSizeBits(lane_size) - 1));
    InstructionOperand tempDup = g.TempSimd128Register();
    selector->Emit(kArm64ISplat | LaneSizeField::encode(lane_size), tempDup,
                   tempAnd);
    InstructionOperand tempNeg = g.TempSimd128Register();
    selector->Emit(kArm64INeg | LaneSizeField::encode(lane_size), tempNeg,
                   tempDup);
    selector->Emit(kArm64UShl | LaneSizeField::encode(lane_size),
                   g.DefineAsRegister(node), g.UseRegister(op.input()),
                   tempNeg);
  }
}

namespace {
bool isSimdZero(InstructionSelector* selector, OpIndex node) {
  const Operation& op = selector->Get(node);
  if (auto constant = op.TryCast<Simd128ConstantOp>()) {
    return constant->IsZero();
  }
  return false;
}

std::optional<InstructionCode> CanBeScalarReplace(
    InstructionSelector* selector, Simd128ReplaceLaneOp::Kind kind,
    OpIndex node) {
  if (isSimdZero(selector, node)) {
    // TODO(sparker): Support I16 and F16.
    switch (kind) {
      default:
        break;
      case Simd128ReplaceLaneOp::Kind::kI32x4:
        return kArm64Float32MoveU32;
      case Simd128ReplaceLaneOp::Kind::kI64x2:
        return kArm64Float64MoveU64;
      case Simd128ReplaceLaneOp::Kind::kF32x4:
        return kArm64Float32Move;
      case Simd128ReplaceLaneOp::Kind::kF64x2:
        return kArm64Float64Move;
    }
  }
  return {};
}

std::optional<InstructionCode> CanBeScalarMove(InstructionSelector* selector,
                                               Simd128ReplaceLaneOp::Kind kind,
                                               OpIndex node) {
  if (isSimdZero(selector, node)) {
    // TODO(sparker): Support I16 and F16.
    switch (kind) {
      default:
        break;
      case Simd128ReplaceLaneOp::Kind::kI32x4:
      case Simd128ReplaceLaneOp::Kind::kF32x4:
        return kArm64Float32Move;
      case Simd128ReplaceLaneOp::Kind::kI64x2:
      case Simd128ReplaceLaneOp::Kind::kF64x2:
        return kArm64Float64Move;
    }
  }
  return {};
}

}  // namespace

void VisitRRIR(InstructionSelector* selector, InstructionCode opcode,
               OpIndex node) {
  const Simd128ReplaceLaneOp& op = selector->Cast<Simd128ReplaceLaneOp>(node);
  Arm64OperandGenerator g(selector);

  if (op.lane == 0) {
    if (auto scalar_opcode = CanBeScalarReplace(selector, op.kind, op.into())) {
      // If we're replacing lane zero, of a simd vector of zeros, we can just
      // do a scalar mov instead as this will zero the remaining contents of
      // the aliasing Neon register.
      selector->Emit(scalar_opcode.value(), g.DefineAsRegister(node),
                     g.UseRegister(op.new_lane()));
      return;
    }
  }
  selector->Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.into()),
                 g.UseImmediate(op.lane), g.UseUniqueRegister(op.new_lane()));
}

void VisitRRII(InstructionSelector* selector, InstructionCode opcode,
               OpIndex node) {
  const Simd128MoveLaneOp& op = selector->Cast<Simd128MoveLaneOp>(node);
  Arm64OperandGenerator g(selector);

  if (op.into_lane == 0 && op.from_lane == 0) {
    if (auto scalar_opcode = CanBeScalarMove(selector, op.kind, op.into())) {
      // If we're replacing lane zero, of a simd vector of zeros, we can just
      // do a scalar mov instead as this will zero the remaining contents of
      // the aliasing Neon register.
      selector->Emit(scalar_opcode.value(), g.DefineAsRegister(node),
                     g.UseRegister(op.from()));
      return;
    }
  }
  selector->Emit(opcode, g.DefineSameAsFirst(node), g.UseRegister(op.into()),
                 g.UseRegister(op.from()), g.UseImmediate(op.from_lane),
                 g.UseImmediate(op.into_lane));
}
#endif  // V8_ENABLE_SIMD128

void VisitRRO(InstructionSelector* selector, ArchOpcode opcode, OpIndex node,
              ImmediateMode operand_mode) {
  Arm64OperandGenerator g(selector);
  const Operation& op = selector->Get(node);
  DCHECK_EQ(op.input_count, 2);
  selector->Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input(0)),
                 g.UseOperand(op.input(1), operand_mode));
}

struct ExtendingLoadMatcher {
  ExtendingLoadMatcher(OpIndex node, InstructionSelector* selector)
      : matches_(false), selector_(selector), immediate_(0) {
    Initialize(node);
  }

  bool Matches() const { return matches_; }

  OpIndex base() const {
    DCHECK(Matches());
    return base_;
  }
  int64_t immediate() const {
    DCHECK(Matches());
    return immediate_;
  }
  ArchOpcode opcode() const {
    DCHECK(Matches());
    return opcode_;
  }

 private:
  bool matches_;
  InstructionSelector* selector_;
  OpIndex base_{};
  int64_t immediate_;
  ArchOpcode opcode_;

  void Initialize(OpIndex node) {
    const ShiftOp& shift = selector_->Get(node).template Cast<ShiftOp>();
    DCHECK(shift.kind == ShiftOp::Kind::kShiftRightArithmetic ||
           shift.kind == ShiftOp::Kind::kShiftRightArithmeticShiftOutZeros);
    // When loading a 64-bit value and shifting by 32, we should
    // just load and sign-extend the interesting 4 bytes instead.
    // This happens, for example, when we're loading and untagging SMIs.
    const Operation& lhs = selector_->Get(shift.left());
    int64_t constant_rhs;

    if (lhs.Is<LoadOp>() &&
        selector_->MatchIntegralWord64Constant(shift.right(), &constant_rhs) &&
        constant_rhs == 32 && selector_->CanCover(node, shift.left())) {
      Arm64OperandGenerator g(selector_);
      const LoadOp& load = lhs.Cast<LoadOp>();
      base_ = load.base();
      opcode_ = kArm64Ldrsw;
      if (load.index().has_value()) {
        int64_t index_constant;
        if (selector_->MatchIntegralWord64Constant(load.index().value(),
                                                   &index_constant)) {
          DCHECK_EQ(load.element_size_log2, 0);
          immediate_ = index_constant + 4;
          matches_ = g.CanBeImmediate(immediate_, kLoadStoreImm32);
        }
      } else {
        immediate_ = load.offset + 4;
        matches_ = g.CanBeImmediate(immediate_, kLoadStoreImm32);
      }
    }
  }
};

bool TryMatchExtendingLoad(InstructionSelector* selector, OpIndex node) {
  ExtendingLoadMatcher m(node, selector);
  return m.Matches();
}

bool TryEmitExtendingLoad(InstructionSelector* selector, OpIndex node) {
  ExtendingLoadMatcher m(node, selector);
  Arm64OperandGenerator g(selector);
  if (m.Matches()) {
    InstructionOperand inputs[2];
    inputs[0] = g.UseRegister(m.base());
    InstructionCode opcode =
        m.opcode() | AddressingModeField::encode(kMode_MRI);
    DCHECK(is_int32(m.immediate()));
    inputs[1] = g.TempImmediate(static_cast<int32_t>(m.immediate()));
    InstructionOperand outputs[] = {g.DefineAsRegister(node)};
    selector->Emit(opcode, arraysize(outputs), outputs, arraysize(inputs),
                   inputs);
    return true;
  }
  return false;
}

bool TryMatchAnyShift(InstructionSelector* selector, OpIndex node,
                      OpIndex input_node, InstructionCode* opcode, bool try_ror,
                      RegisterRepresentation rep) {
  Arm64OperandGenerator g(selector);

  if (!selector->CanCover(node, input_node)) return false;
  if (const ShiftOp* shift = selector->Get(input_node).TryCast<ShiftOp>()) {
    // Differently to Turbofan, the representation should always match.
    DCHECK_EQ(shift->rep, rep);
    if (shift->rep != rep) return false;
    if (!g.IsIntegerConstant(shift->right())) return false;

    switch (shift->kind) {
      case ShiftOp::Kind::kShiftLeft:
        *opcode |= AddressingModeField::encode(kMode_Operand2_R_LSL_I);
        return true;
      case ShiftOp::Kind::kShiftRightLogical:
        *opcode |= AddressingModeField::encode(kMode_Operand2_R_LSR_I);
        return true;
      case ShiftOp::Kind::kShiftRightArithmetic:
      case ShiftOp::Kind::kShiftRightArithmeticShiftOutZeros:
        if (rep == WordRepresentation::Word64() &&
            TryMatchExtendingLoad(selector, input_node)) {
          return false;
        }
        *opcode |= AddressingModeField::encode(kMode_Operand2_R_ASR_I);
        return true;
      case ShiftOp::Kind::kRotateRight:
        if (try_ror) {
          *opcode |= AddressingModeField::encode(kMode_Operand2_R_ROR_I);
          return true;
        }
        return false;
      case ShiftOp::Kind::kRotateLeft:
        return false;
    }
  }
  return false;
}

bool TryMatchBitwiseAndSmallMask(OperationMatcher& matcher, OpIndex op,
                                 OpIndex* left, int32_t* mask) {
  if (const ChangeOp* change_op =
          matcher.TryCast<Opmask::kChangeInt32ToInt64>(op)) {
    return TryMatchBitwiseAndSmallMask(matcher, change_op->input(), left, mask);
  }
  if (const WordBinopOp* bitwise_and =
          matcher.TryCast<Opmask::kWord32BitwiseAnd>(op)) {
    if (matcher.MatchIntegralWord32Constant(bitwise_and->right(), mask) &&
        (*mask == 0xFF || *mask == 0xFFFF)) {
      *left = bitwise_and->left();
      return true;
    }
    if (matcher.MatchIntegralWord32Constant(bitwise_and->left(), mask) &&
        (*mask == 0xFF || *mask == 0xFFFF)) {
      *left = bitwise_and->right();
      return true;
    }
  }
  return false;
}

bool TryMatchSignExtendShift(InstructionSelector* selector, OpIndex op,
                             OpIndex* left, int32_t* shift_by) {
  if (const ChangeOp* change_op =
          selector->TryCast<Opmask::kChangeInt32ToInt64>(op)) {
    return TryMatchSignExtendShift(selector, change_op->input(), left,
                                   shift_by);
  }

  if (const ShiftOp* sar =
          selector->TryCast<Opmask::kWord32ShiftRightArithmetic>(op)) {
    const Operation& sar_lhs = selector->Get(sar->left());
    if (sar_lhs.Is<Opmask::kWord32ShiftLeft>() &&
        selector->CanCover(op, sar->left())) {
      const ShiftOp& shl = sar_lhs.Cast<ShiftOp>();
      int32_t sar_by, shl_by;
      if (selector->MatchIntegralWord32Constant(sar->right(), &sar_by) &&
          selector->MatchIntegralWord32Constant(shl.right(), &shl_by) &&
          sar_by == shl_by && (sar_by == 16 || sar_by == 24)) {
        *left = shl.left();
        *shift_by = sar_by;
        return true;
      }
    }
  }
  return false;
}

bool TryMatchAnyExtend(Arm64OperandGenerator* g, InstructionSelector* selector,
                       OpIndex node, OpIndex left_node, OpIndex right_node,
                       InstructionOperand* left_op,
                       InstructionOperand* right_op, InstructionCode* opcode,
                       RegisterRepresentation rep) {
  if (!selector->CanCover(node, right_node)) return false;

  const Operation& right = selector->Get(right_node);
  OpIndex bitwise_and_left;
  int32_t mask;
  if (TryMatchBitwiseAndSmallMask(*selector, right_node, &bitwise_and_left,
                                  &mask)) {
    *left_op = g->UseRegister(left_node);
    *right_op = g->UseRegister(bitwise_and_left);
    *opcode |= AddressingModeField::encode(
        (mask == 0xFF) ? kMode_Operand2_R_UXTB : kMode_Operand2_R_UXTH);
    return true;
  }

  OpIndex shift_input_left;
  int32_t shift_by;
  if (TryMatchSignExtendShift(selector, right_node, &shift_input_left,
                              &shift_by)) {
    *left_op = g->UseRegister(left_node);
    *right_op = g->UseRegister(shift_input_left);
    *opcode |= AddressingModeField::encode(
        (shift_by == 24) ? kMode_Operand2_R_SXTB : kMode_Operand2_R_SXTH);
    return true;
  }

  if (const ChangeOp* change_op =
          right.TryCast<Opmask::kChangeInt32ToInt64>()) {
    // Use extended register form.
    *opcode |= AddressingModeField::encode(kMode_Operand2_R_SXTW);
    *left_op = g->UseRegister(left_node);
    *right_op = g->UseRegister(change_op->input());
    return true;
  }

  if (const ChangeOp* change_op =
          right.TryCast<Opmask::kChangeUint32ToUint64>();
      change_op && rep == RegisterRepresentation::Word64()) {
    // If the input is already zero-extended, the change emits no code and the
    // plain register form is at least as fast.
    if (selector->ZeroExtendsWord32ToWord64(change_op->input())) return false;
    *opcode |= AddressingModeField::encode(kMode_Operand2_R_UXTW);
    *left_op = g->UseRegister(left_node);
    *right_op = g->UseRegister(change_op->input());
    return true;
  }
  return false;
}

// Matches the address base + index of a load or store whose index is x << k
// or (x << k) + c, for k the shift of a scaled register offset. The offset c
// is added to the base instead, so that the access scales x itself:
//   add tmp, base, #c
//   ldr dst, [tmp, x, lsl #k]
// A zero-extended 32-bit x is extended by the access, as is an index that is
// only a zero-extended 32-bit value:
//   ldr dst, [base, w, uxtw]
// Returns the addressing mode, or kMode_None if nothing matches.
AddressingMode TryMatchLoadStoreShift(Arm64OperandGenerator* g,
                                      InstructionSelector* selector,
                                      MemoryRepresentation rep, OpIndex node,
                                      OpIndex base, OpIndex index,
                                      InstructionOperand* base_op,
                                      InstructionOperand* index_op,
                                      InstructionOperand* shift_immediate_op) {
  if (!selector->CanCover(node, index)) return kMode_None;
  if (const ChangeOp* change =
          selector->Get(index).TryCast<Opmask::kChangeUint32ToUint64>()) {
    // If the input is already zero-extended, the change emits no code and the
    // plain register offset is at least as fast.
    if (selector->ZeroExtendsWord32ToWord64(change->input())) return kMode_None;
    *base_op = g->UseRegister(base);
    *index_op = g->UseRegister(change->input());
    *shift_immediate_op = g->TempImmediate(0);
    return kMode_Operand2_R_UXTW_I;
  }
  OpIndex shifted = index;
  int64_t offset = 0;
  // Match index = (x << k) + c, with c an add or sub immediate.
  if (const WordBinopOp* add =
          selector->Get(index).TryCast<Opmask::kWord64Add>()) {
    if (!selector->MatchSignedIntegralConstant(add->right(), &offset) ||
        !is_int32(offset) ||
        !(g->CanBeImmediate(offset, kArithmeticImm) ||
          g->CanBeImmediate(-offset, kArithmeticImm)) ||
        !selector->CanCover(index, add->left())) {
      return kMode_None;
    }
    shifted = add->left();
  }
  // Match x << k, with k the log2 of the access size.
  const ShiftOp* shift = selector->Get(shifted).TryCast<Opmask::kShiftLeft>();
  if (shift == nullptr || shift->rep != RegisterRepresentation::WordPtr()) {
    return kMode_None;
  }
  if (!g->CanBeLoadStoreShiftImmediate(shift->right(), rep)) return kMode_None;

  if (offset == 0) {
    *base_op = g->UseRegister(base);
  } else {
    // Emit add/sub tmp, base, #|c| and use tmp as the base.
    *base_op = g->TempRegister();
    selector->Emit(
        offset > 0 ? kArm64Add : kArm64Sub, *base_op, g->UseRegister(base),
        g->TempImmediate(static_cast<int32_t>(offset > 0 ? offset : -offset)));
  }
  *shift_immediate_op = g->UseImmediate(shift->right());
  // x = ChangeUint32ToUint64(w): access [base, w, uxtw #k].
  if (const ChangeOp* change = selector->Get(shift->left())
                                   .TryCast<Opmask::kChangeUint32ToUint64>()) {
    *index_op = g->UseRegister(change->input());
    return kMode_Operand2_R_UXTW_I;
  }
  // Otherwise access [base, x, lsl #k].
  *index_op = g->UseRegister(shift->left());
  return kMode_Operand2_R_LSL_I;
}

// Bitfields describing binary operator properties:
// CanCommuteField is true if we can switch the two operands, potentially
// requiring commuting the flags continuation condition.
using CanCommuteField = base::BitField8<bool, 1, 1>;
// MustCommuteCondField is true when we need to commute the flags continuation
// condition in order to switch the operands.
using MustCommuteCondField = base::BitField8<bool, 2, 1>;
// IsComparisonField is true when the operation is a comparison and has no other
// result other than the condition.
using IsComparisonField = base::BitField8<bool, 3, 1>;
// IsAddSubField is true when an instruction is encoded as ADD or SUB.
using IsAddSubField = base::BitField8<bool, 4, 1>;

// Get properties of a binary operator.
uint8_t GetBinopProperties(InstructionCode opcode) {
  uint8_t result = 0;
  switch (opcode) {
    case kArm64Cmp32:
    case kArm64Cmp:
      // We can commute CMP by switching the inputs and commuting
      // the flags continuation.
      result = CanCommuteField::update(result, true);
      result = MustCommuteCondField::update(result, true);
      result = IsComparisonField::update(result, true);
      // The CMP and CMN instructions are encoded as SUB or ADD
      // with zero output register, and therefore support the same
      // operand modes.
      result = IsAddSubField::update(result, true);
      break;
    case kArm64Cmn32:
    case kArm64Cmn:
      result = CanCommuteField::update(result, true);
      result = IsComparisonField::update(result, true);
      result = IsAddSubField::update(result, true);
      break;
    case kArm64Add32:
    case kArm64Add:
      result = CanCommuteField::update(result, true);
      result = IsAddSubField::update(result, true);
      break;
    case kArm64Sub32:
    case kArm64Sub:
      result = IsAddSubField::update(result, true);
      break;
    case kArm64Tst32:
    case kArm64Tst:
      result = CanCommuteField::update(result, true);
      result = IsComparisonField::update(result, true);
      break;
    case kArm64And32:
    case kArm64And:
    case kArm64Or32:
    case kArm64Or:
    case kArm64Eor32:
    case kArm64Eor:
      result = CanCommuteField::update(result, true);
      break;
    default:
      UNREACHABLE();
  }
  DCHECK_IMPLIES(MustCommuteCondField::decode(result),
                 CanCommuteField::decode(result));
  return result;
}

// Shared routine for multiple binary operations.
template <typename Matcher>
void VisitBinop(InstructionSelector* selector, OpIndex node, ArchOpcode opcode,
                ImmediateMode operand_mode) {
  FlagsContinuation cont;
  VisitBinop<Matcher>(selector, node, opcode, operand_mode, &cont);
}

void VisitBinopImpl(InstructionSelector* selector, OpIndex binop_idx,
                    OpIndex left_node, OpIndex right_node,
                    RegisterRepresentation rep, InstructionCode opcode,
                    ImmediateMode operand_mode, FlagsContinuation* cont) {
  DCHECK(!cont->IsConditionalTrap() && !cont->IsConditionalBranch());
  Arm64OperandGenerator g(selector);
  constexpr uint32_t kMaxFlagSetInputs = 3;
  constexpr uint32_t kMaxSelectInputs = 2;
  constexpr uint32_t kMaxInputs = kMaxFlagSetInputs + kMaxSelectInputs;
  InstructionOperand inputs[kMaxInputs];
  size_t input_count = 0;
  InstructionOperand outputs[1];
  size_t output_count = 0;

  uint8_t properties = GetBinopProperties(opcode);
  bool can_commute = CanCommuteField::decode(properties);
  bool must_commute_cond = MustCommuteCondField::decode(properties);
  bool is_add_sub = IsAddSubField::decode(properties);

  if (g.CanBeImmediate(right_node, operand_mode)) {
    inputs[input_count++] = g.UseRegister(left_node);
    inputs[input_count++] = g.UseImmediate(right_node);
  } else if (can_commute && g.CanBeImmediate(left_node, operand_mode)) {
    if (must_commute_cond) cont->Commute();
    inputs[input_count++] = g.UseRegister(right_node);
    inputs[input_count++] = g.UseImmediate(left_node);
  } else if (is_add_sub &&
             TryMatchAnyExtend(&g, selector, binop_idx, left_node, right_node,
                               &inputs[0], &inputs[1], &opcode, rep)) {
    input_count += 2;
  } else if (is_add_sub && can_commute &&
             TryMatchAnyExtend(&g, selector, binop_idx, right_node, left_node,
                               &inputs[0], &inputs[1], &opcode, rep)) {
    if (must_commute_cond) cont->Commute();
    input_count += 2;
  } else if (TryMatchAnyShift(selector, binop_idx, right_node, &opcode,
                              !is_add_sub, rep)) {
    const ShiftOp& shift = selector->Get(right_node).Cast<ShiftOp>();
    inputs[input_count++] = g.UseRegisterOrImmediateZero(left_node);
    inputs[input_count++] = g.UseRegister(shift.left());
    // We only need at most the last 6 bits of the shift.
    int64_t constant;
    selector->MatchSignedIntegralConstant(shift.right(), &constant);
    inputs[input_count++] = g.UseImmediate(static_cast<int>(constant & 0x3F));
  } else if (can_commute && TryMatchAnyShift(selector, binop_idx, left_node,
                                             &opcode, !is_add_sub, rep)) {
    if (must_commute_cond) cont->Commute();
    const ShiftOp& shift = selector->Get(left_node).Cast<ShiftOp>();
    inputs[input_count++] = g.UseRegisterOrImmediateZero(right_node);
    inputs[input_count++] = g.UseRegister(shift.left());
    // We only need at most the last 6 bits of the shift.
    int64_t constant;
    selector->MatchSignedIntegralConstant(shift.right(), &constant);
    inputs[input_count++] = g.UseImmediate(static_cast<int>(constant & 0x3F));
  } else {
    inputs[input_count++] = g.UseRegisterOrImmediateZero(left_node);
    inputs[input_count++] = g.UseRegister(right_node);
  }

  if (!IsComparisonField::decode(properties)) {
    outputs[output_count++] = g.DefineAsRegister(binop_idx);
  }

  if (cont->IsSelect()) {
    // Keep the values live until the end so that we can use operations that
    // write registers to generate the condition, without accidently
    // overwriting the inputs.
    inputs[input_count++] = g.UseRegisterAtEnd(cont->true_value());
    inputs[input_count++] = g.UseRegisterAtEnd(cont->false_value());
  } else if (cont->IsBranch() && cont->hint() != BranchHint::kNone) {
    opcode |= BranchHintField::encode(true);
  }
  DCHECK_NE(0u, input_count);
  DCHECK((output_count != 0) || IsComparisonField::decode(properties));
  DCHECK_GE(arraysize(inputs), input_count);
  DCHECK_GE(arraysize(outputs), output_count);

  selector->EmitWithContinuation(opcode, output_count, outputs, input_count,
                                 inputs, cont);
}

// Shared routine for multiple binary operations.
void VisitBinop(InstructionSelector* selector, OpIndex binop_idx,
                RegisterRepresentation rep, InstructionCode opcode,
                ImmediateMode operand_mode, FlagsContinuation* cont) {
  const Operation& binop = selector->Get(binop_idx);
  OpIndex left_node = binop.input(0);
  OpIndex right_node = binop.input(1);
  return VisitBinopImpl(selector, binop_idx, left_node, right_node, rep, opcode,
                        operand_mode, cont);
}

void VisitBinop(InstructionSelector* selector, OpIndex node,
                RegisterRepresentation rep, ArchOpcode opcode,
                ImmediateMode operand_mode) {
  FlagsContinuation cont;
  VisitBinop(selector, node, rep, opcode, operand_mode, &cont);
}

std::tuple<OpIndex, OpIndex> GetBinopLeftRightCstOnTheRight(
    InstructionSelector* selector, const WordBinopOp& binop) {
  OpIndex left = binop.left();
  OpIndex right = binop.right();
  if (!selector->Is<ConstantOp>(right) &&
      WordBinopOp::IsCommutative(binop.kind) &&
      selector->Is<ConstantOp>(left)) {
    std::swap(left, right);
  }
  return {left, right};
}

void VisitAddSub(InstructionSelector* selector, OpIndex node, ArchOpcode opcode,
                 ArchOpcode negate_opcode) {
  Arm64OperandGenerator g(selector);
  const WordBinopOp& add_sub = selector->Get(node).Cast<WordBinopOp>();
  auto [left, right] = GetBinopLeftRightCstOnTheRight(selector, add_sub);

  if (std::optional<int64_t> constant_rhs =
          g.GetOptionalIntegerConstant(right)) {
    if (constant_rhs < 0 && constant_rhs > std::numeric_limits<int>::min() &&
        g.CanBeImmediate(-*constant_rhs, kArithmeticImm)) {
      selector->Emit(negate_opcode, g.DefineAsRegister(node),
                     g.UseRegister(left),
                     g.TempImmediate(static_cast<int32_t>(-*constant_rhs)));
      return;
    }
  }
  VisitBinop(selector, node, add_sub.rep, opcode, kArithmeticImm);
}

// For multiplications by immediate of the form x * (2^k + 1), where k > 0,
// return the value of k, otherwise return zero. This is used to reduce the
// multiplication to addition with left shift: x + (x << k).
template <typename Matcher>
int32_t LeftShiftForReducedMultiply(Matcher* m) {
  DCHECK(m->IsInt32Mul() || m->IsInt64Mul());
  if (m->right().HasResolvedValue() && m->right().ResolvedValue() >= 3) {
    uint64_t value_minus_one = m->right().ResolvedValue() - 1;
    if (base::bits::IsPowerOfTwo(value_minus_one)) {
      return base::bits::WhichPowerOfTwo(value_minus_one);
    }
  }
  return 0;
}

// For multiplications by immediate of the form x * (2^k + 1), where k > 0,
// return the value of k, otherwise return zero. This is used to reduce the
// multiplication to addition with left shift: x + (x << k).
int32_t LeftShiftForReducedMultiply(InstructionSelector* selector,
                                    OpIndex rhs) {
  Arm64OperandGenerator g(selector);
  if (auto constant = g.GetOptionalIntegerConstant(rhs)) {
    int64_t value_minus_one = constant.value() - 1;
    if (base::bits::IsPowerOfTwo(value_minus_one)) {
      return base::bits::WhichPowerOfTwo(value_minus_one);
    }
  }
  return 0;
}

// Try to match Add(Mul(x, y), z) and emit Madd(x, y, z) for it.
template <typename MultiplyOpmaskT>
bool TryEmitMultiplyAdd(InstructionSelector* selector, OpIndex add, OpIndex lhs,
                        OpIndex rhs, InstructionCode madd_opcode) {
  const Operation& add_lhs = selector->Get(lhs);
  if (!add_lhs.Is<MultiplyOpmaskT>() || !selector->CanCover(add, lhs)) {
    return false;
  }
  // Check that multiply can't be reduced to an addition with shift later on.
  const WordBinopOp& mul = add_lhs.Cast<WordBinopOp>();
  if (LeftShiftForReducedMultiply(selector, mul.right()) != 0) return false;

  Arm64OperandGenerator g(selector);
  selector->Emit(madd_opcode, g.DefineAsRegister(add),
                 g.UseRegister(mul.left()), g.UseRegister(mul.right()),
                 g.UseRegister(rhs));
  return true;
}

bool TryEmitMultiplyAddInt32(InstructionSelector* selector, OpIndex add,
                             OpIndex lhs, OpIndex rhs) {
  return TryEmitMultiplyAdd<Opmask::kWord32Mul>(selector, add, lhs, rhs,
                                                kArm64Madd32);
}

bool TryEmitMultiplyAddInt64(InstructionSelector* selector, OpIndex add,
                             OpIndex lhs, OpIndex rhs) {
  return TryEmitMultiplyAdd<Opmask::kWord64Mul>(selector, add, lhs, rhs,
                                                kArm64Madd);
}

// Try to match Mul(Sub(0, x), y) and emit Mneg(x, y) for it.
template <typename SubtractOpmaskT>
bool TryEmitMultiplyNegate(InstructionSelector* selector, OpIndex mul,
                           OpIndex lhs, OpIndex rhs,
                           InstructionCode mneg_opcode) {
  const Operation& mul_lhs = selector->Get(lhs);
  if (!mul_lhs.Is<SubtractOpmaskT>() || !selector->CanCover(mul, lhs)) {
    return false;
  }
  const WordBinopOp& sub = mul_lhs.Cast<WordBinopOp>();
  Arm64OperandGenerator g(selector);
  std::optional<int64_t> sub_lhs_constant =
      g.GetOptionalIntegerConstant(sub.left());
  if (!sub_lhs_constant.has_value() || sub_lhs_constant != 0) return false;
  selector->Emit(mneg_opcode, g.DefineAsRegister(mul),
                 g.UseRegister(sub.right()), g.UseRegister(rhs));
  return true;
}

bool TryEmitMultiplyNegateInt32(InstructionSelector* selector, OpIndex mul,
                                OpIndex lhs, OpIndex rhs) {
  return TryEmitMultiplyNegate<Opmask::kWord32Sub>(selector, mul, lhs, rhs,
                                                   kArm64Mneg32);
}

bool TryEmitMultiplyNegateInt64(InstructionSelector* selector, OpIndex mul,
                                OpIndex lhs, OpIndex rhs) {
  return TryEmitMultiplyNegate<Opmask::kWord64Sub>(selector, mul, lhs, rhs,
                                                   kArm64Mneg);
}

// Try to match Sub(a, Mul(x, y)) and emit Msub(x, y, a) for it.
template <typename MultiplyOpmaskT>
bool TryEmitMultiplySub(InstructionSelector* selector, OpIndex node,
                        InstructionCode msub_opbocde) {
  const WordBinopOp& sub = selector->Get(node).Cast<WordBinopOp>();
  DCHECK_EQ(sub.kind, WordBinopOp::Kind::kSub);

  // Select Msub(x, y, a) for Sub(a, Mul(x, y)).
  const Operation& sub_rhs = selector->Get(sub.right());
  if (sub_rhs.Is<MultiplyOpmaskT>() && selector->CanCover(node, sub.right())) {
    const WordBinopOp& mul = sub_rhs.Cast<WordBinopOp>();
    if (LeftShiftForReducedMultiply(selector, mul.right()) == 0) {
      Arm64OperandGenerator g(selector);
      selector->Emit(msub_opbocde, g.DefineAsRegister(node),
                     g.UseRegister(mul.left()), g.UseRegister(mul.right()),
                     g.UseRegister(sub.left()));
      return true;
    }
  }
  return false;
}

std::tuple<InstructionCode, ImmediateMode> GetStoreOpcodeAndImmediate(
    MemoryRepresentation stored_rep, bool paired) {
  switch (stored_rep) {
    case MemoryRepresentation::Int8():
    case MemoryRepresentation::Uint8():
      CHECK(!paired);
      return {kArm64Strb, kLoadStoreImm8};
    case MemoryRepresentation::Int16():
    case MemoryRepresentation::Uint16():
      CHECK(!paired);
      return {kArm64Strh, kLoadStoreImm16};
    case MemoryRepresentation::Int32():
    case MemoryRepresentation::Uint32():
      return {paired ? kArm64StrWPair : kArm64StrW, kLoadStoreImm32};
    case MemoryRepresentation::Int64():
    case MemoryRepresentation::Uint64():
      return {paired ? kArm64StrPair : kArm64Str, kLoadStoreImm64};
    case MemoryRepresentation::Float16():
      CHECK(!paired);
      return {kArm64StrVh, kLoadStoreImm16};
    case MemoryRepresentation::Float32():
      CHECK(!paired);
      return {kArm64StrVs, kLoadStoreImm32};
    case MemoryRepresentation::Float64():
      CHECK(!paired);
      return {kArm64StrVd, kLoadStoreImm64};
    case MemoryRepresentation::AnyTagged():
    case MemoryRepresentation::TaggedPointer():
    case MemoryRepresentation::TaggedSigned():
      if (paired) {
        // There is an inconsistency here on how we treat stores vs. paired
        // stores. In the normal store case we have special opcodes for
        // compressed fields and the backend decides whether to write 32 or 64
        // bits. However, for pairs this does not make sense, since the
        // paired values could have different representations (e.g.,
        // compressed paired with word32). Therefore, we decide on the actual
        // machine representation already in instruction selection.
#ifdef V8_COMPRESS_POINTERS
        static_assert(ElementSizeLog2Of(MachineRepresentation::kTagged) == 2);
        return {kArm64StrWPair, kLoadStoreImm32};
#else
        static_assert(ElementSizeLog2Of(MachineRepresentation::kTagged) == 3);
        return {kArm64StrPair, kLoadStoreImm64};
#endif
      }
      return {kArm64StrCompressTagged,
              COMPRESS_POINTERS_BOOL ? kLoadStoreImm32 : kLoadStoreImm64};
    case MemoryRepresentation::AnyUncompressedTagged():
    case MemoryRepresentation::UncompressedTaggedPointer():
    case MemoryRepresentation::UncompressedTaggedSigned():
      CHECK(!paired);
      return {kArm64Str, kLoadStoreImm64};
    case MemoryRepresentation::ProtectedPointer():
      // We never store directly to protected pointers from generated code.
      UNREACHABLE();
    case MemoryRepresentation::TrustedPointer():
      return {kArm64StrTrustedPointer, kLoadStoreImm32};
    case MemoryRepresentation::SandboxedPointer():
      CHECK(!paired);
      return {kArm64StrEncodeSandboxedPointer, kLoadStoreImm64};
    case MemoryRepresentation::Simd128():
      CHECK(!paired);
      return {kArm64StrVq, kLoadStoreImm128};
    case MemoryRepresentation::Simd256():
      UNREACHABLE();
  }
}

}  // namespace

void InstructionSelector::VisitTraceInstruction(OpIndex node) {}

void InstructionSelector::VisitStackSlot(OpIndex node) {
  const StackSlotOp& stack_slot = Cast<StackSlotOp>(node);
  int slot = frame_->AllocateSpillSlot(stack_slot.size, stack_slot.alignment,
                                       stack_slot.is_tagged);
  OperandGenerator g(this);

  Emit(kArchStackSlot, g.DefineAsRegister(node),
       sequence()->AddImmediate(Constant(slot)), 0, nullptr);
}

void InstructionSelector::VisitAbortCSADcheck(OpIndex node) {
  Arm64OperandGenerator g(this);
  const AbortCSADcheckOp& op = Cast<AbortCSADcheckOp>(node);
  Emit(kArchAbortCSADcheck, g.NoOutput(), g.UseFixed(op.message(), x1));
}

void EmitLoad(InstructionSelector* selector, OpIndex node,
              InstructionCode opcode, InstructionOperand output,
              ImmediateMode immediate_mode, MemoryRepresentation rep) {
  Arm64OperandGenerator g(selector);
  const LoadOp& load = selector->Get(node).Cast<LoadOp>();

  // The LoadStoreSimplificationReducer transforms all loads into
  // *(base + index).
  OpIndex base = load.base();
  OpIndex index = load.index().value();
  DCHECK_EQ(load.offset, 0);
  DCHECK_EQ(load.element_size_log2, 0);

  InstructionOperand inputs[3];
  size_t input_count = 0;

  const Operation& base_op = selector->Get(base);
  int64_t index_constant;
  const bool is_index_constant =
      selector->MatchSignedIntegralConstant(index, &index_constant);
  if (base_op.Is<Opmask::kExternalConstant>() && is_index_constant) {
    const ConstantOp& constant_base = base_op.Cast<ConstantOp>();
    if (selector->CanAddressRelativeToRootsRegister(
            constant_base.external_reference())) {
      ptrdiff_t const delta =
          index_constant +
          MacroAssemblerBase::RootRegisterOffsetForExternalReference(
              selector->isolate(), constant_base.external_reference());
      input_count = 1;
      // Check that the delta is a 32-bit integer due to the limitations of
      // immediate operands.
      if (is_int32(delta)) {
        inputs[0] = g.UseImmediate(static_cast<int32_t>(delta));
        opcode |= AddressingModeField::encode(kMode_Root);
        selector->Emit(opcode, 1, &output, input_count, inputs);
        return;
      }
    }
  }

  if (base_op.Is<LoadRootRegisterOp>() && is_index_constant) {
    DCHECK(is_index_constant);
    input_count = 1;
    inputs[0] = g.UseImmediate64(index_constant);
    opcode |= AddressingModeField::encode(kMode_Root);
    selector->Emit(opcode, 1, &output, input_count, inputs);
    return;
  }

  if (is_index_constant) {
    inputs[0] = g.UseRegister(base);
    if (g.CanBeImmediate(index_constant, immediate_mode)) {
      input_count = 2;
      inputs[1] = g.UseImmediate64(index_constant);
      opcode |= AddressingModeField::encode(kMode_MRI);
    } else {
      input_count = 2;
      inputs[1] = g.UseRegister(index);
      opcode |= AddressingModeField::encode(kMode_MRR);
    }
  } else {
    AddressingMode mode =
        TryMatchLoadStoreShift(&g, selector, rep, node, base, index, &inputs[0],
                               &inputs[1], &inputs[2]);
    if (mode != kMode_None) {
      input_count = 3;
      opcode |= AddressingModeField::encode(mode);
    } else {
      input_count = 2;
      inputs[0] = g.UseRegister(base);
      inputs[1] = g.UseRegister(index);
      opcode |= AddressingModeField::encode(kMode_MRR);
    }
  }
  selector->Emit(opcode, 1, &output, input_count, inputs);
}

#if V8_ENABLE_SIMD128
namespace {
// Manually add base and index into a register to get the actual address.
// This should be used prior to instructions that only support
// immediate/post-index addressing, like ld1 and st1.
InstructionOperand EmitAddBeforeLoadOrStore(InstructionSelector* selector,
                                            OpIndex node,
                                            InstructionCode* opcode) {
  Arm64OperandGenerator g(selector);
  *opcode |= AddressingModeField::encode(kMode_MRI);
  const Operation& op = selector->Get(node);
  DCHECK_LE(2, op.input_count);
  // TODO(nicohartmann): This seems brittle, we should use proper named
  // accessors here.
  OpIndex input0 = op.input(0);
  OpIndex input1 = op.input(1);
  InstructionOperand addr = g.TempRegister();
  auto rhs = g.CanBeImmediate(input1, kArithmeticImm) ? g.UseImmediate(input1)
                                                      : g.UseRegister(input1);
  selector->Emit(kArm64Add, addr, g.UseRegister(input0), rhs);
  return addr;
}
}  // namespace

void InstructionSelector::VisitLoadLane(OpIndex node) {
  const Simd128LaneMemoryOp& load = Cast<Simd128LaneMemoryOp>(node);
  InstructionCode opcode = kArm64LoadLane;
  opcode |= LaneSizeField::encode(
      LaneSizeFromBits(static_cast<uint8_t>(load.lane_size() * kBitsPerByte)));
  if (load.kind.with_trap_handler) {
    opcode |= AccessModeField::encode(kMemoryAccessTrapping);
  }

  Arm64OperandGenerator g(this);
  InstructionOperand addr = EmitAddBeforeLoadOrStore(this, node, &opcode);
  Emit(opcode, g.DefineSameAsFirst(node), g.UseRegister(load.value()),
       g.UseImmediate(load.lane), addr, g.TempImmediate(0));
}

void InstructionSelector::VisitStoreLane(OpIndex node) {
  const Simd128LaneMemoryOp& store = Cast<Simd128LaneMemoryOp>(node);
  InstructionCode opcode = 0;
  if (store.kind.with_trap_handler) {
    opcode |= AccessModeField::encode(kMemoryAccessTrapping);
  }

  constexpr std::pair<ArchOpcode, ImmediateMode> kLaneStores[] = {
      {kArm64StrVb, kLoadStoreImm8},
      {kArm64StrVh, kLoadStoreImm16},
      {kArm64StrVs, kLoadStoreImm32},
      {kArm64StrVd, kLoadStoreImm64}};
  const auto [store_opcode, immediate_mode] =
      kLaneStores[static_cast<uint8_t>(store.lane_kind)];

  Arm64OperandGenerator g(this);
  if (store.lane == 0 && g.CanBeImmediate(store.index(), immediate_mode)) {
    // Emit Str{B,H,S,D}.
    opcode |= store_opcode;
    opcode |= AddressingModeField::encode(kMode_MRI);
    Emit(opcode, g.NoOutput(), g.UseRegister(store.value()),
         g.UseRegister(store.base()), g.UseImmediate(store.index()));
  } else {
    // Emit st1.
    opcode |= kArm64StoreLane;
    opcode |= LaneSizeField::encode(LaneSizeFromBits(
        static_cast<uint8_t>(store.lane_size() * kBitsPerByte)));
    InstructionOperand addr = EmitAddBeforeLoadOrStore(this, node, &opcode);
    Emit(opcode, g.NoOutput(), g.UseRegister(store.value()),
         g.UseImmediate(store.lane), addr, g.TempImmediate(0));
  }
}

void InstructionSelector::VisitLoadTransform(OpIndex node) {
  const Simd128LoadTransformOp& op = Cast<Simd128LoadTransformOp>(node);
  InstructionCode load_opcode = kArchNop;
  bool require_add = false;
  switch (op.transform_kind) {
    case Simd128LoadTransformOp::TransformKind::k8Splat:
      load_opcode = kArm64LoadSplat;
      load_opcode |= LaneSizeField::encode(LaneSize::kL8);
      require_add = true;
      break;
    case Simd128LoadTransformOp::TransformKind::k16Splat:
      load_opcode = kArm64LoadSplat;
      load_opcode |= LaneSizeField::encode(LaneSize::kL16);
      require_add = true;
      break;
    case Simd128LoadTransformOp::TransformKind::k32Splat:
      load_opcode = kArm64LoadSplat;
      load_opcode |= LaneSizeField::encode(LaneSize::kL32);
      require_add = true;
      break;
    case Simd128LoadTransformOp::TransformKind::k64Splat:
      load_opcode = kArm64LoadSplat;
      load_opcode |= LaneSizeField::encode(LaneSize::kL64);
      require_add = true;
      break;
    case Simd128LoadTransformOp::TransformKind::k8x8S:
    case Simd128LoadTransformOp::TransformKind::k8x8U:
    case Simd128LoadTransformOp::TransformKind::k16x4S:
    case Simd128LoadTransformOp::TransformKind::k16x4U:
    case Simd128LoadTransformOp::TransformKind::k32x2S:
    case Simd128LoadTransformOp::TransformKind::k32x2U:
      UNREACHABLE();
    case Simd128LoadTransformOp::TransformKind::k32Zero:
      load_opcode = kArm64LdrVs;
      break;
    case Simd128LoadTransformOp::TransformKind::k64Zero:
      load_opcode = kArm64LdrVd;
      break;
    default:
      UNIMPLEMENTED();
  }
  // ARM64 supports unaligned loads
  DCHECK(!op.load_kind.maybe_unaligned);

  Arm64OperandGenerator g(this);
  InstructionOperand base = g.UseRegister(op.base());
  InstructionOperand index = g.UseRegister(op.index());

  if (require_add) {
    // ld1r uses post-index, so construct address first.
    // TODO(v8:9886) If index can be immediate, use vldr without this add.
    base = EmitAddBeforeLoadOrStore(this, node, &load_opcode);
    index = g.TempImmediate(0);
  } else {
    load_opcode |= AddressingModeField::encode(kMode_MRR);
  }
  if (op.load_kind.with_trap_handler) {
    load_opcode |= AccessModeField::encode(kMemoryAccessTrapping);
  }
  Emit(load_opcode, g.DefineAsRegister(node), base, index);
}
#endif  // V8_ENABLE_SIMD128

#if V8_ENABLE_WEBASSEMBLY
void InstructionSelector::VisitMemoryCopy(OpIndex node) {
  DCHECK(CpuFeatures::IsSupported(MOPS));
  Arm64OperandGenerator g(this);
  const auto& memcpy_op = this->Get(node).Cast<MemoryCopyOp>();

  InstructionOperand inputs[3];
  inputs[0] = g.UseRegister(memcpy_op.dst_base());
  inputs[1] = g.UseRegister(memcpy_op.src_base());
  inputs[2] = g.UseRegister(memcpy_op.num_bytes());

  // Use outputs to represent the clobbered inputs.
  int out1 = g.AllocateVirtualRegister();
  int out2 = g.AllocateVirtualRegister();
  int out3 = g.AllocateVirtualRegister();
  InstructionOperand outputs[3];
  outputs[0] = g.DefineSameAsFirstForVreg(out1);
  outputs[1] = g.DefineSameAsInputForVreg(out2, 1);
  outputs[2] = g.DefineSameAsInputForVreg(out3, 2);

  Emit(kArm64Cpy, arraysize(outputs), outputs, arraysize(inputs), inputs);
}

void InstructionSelector::VisitMemoryFill(OpIndex node) {
  DCHECK(CpuFeatures::IsSupported(MOPS));
  Arm64OperandGenerator g(this);
  const auto& memset_op = this->Get(node).Cast<MemoryFillOp>();

  InstructionOperand inputs[3];
  // This order doesn't match kArm64Set, which will swap the order of 'value'
  // and 'num_bytes'.
  inputs[0] = g.UseRegister(memset_op.dst_base());
  inputs[1] = g.UseRegister(memset_op.value());
  inputs[2] = g.UseRegister(memset_op.num_bytes());

  // Use outputs to represent the clobbered inputs.
  int out1 = g.AllocateVirtualRegister();
  int out2 = g.AllocateVirtualRegister();
  InstructionOperand outputs[2];
  outputs[0] = g.DefineSameAsFirstForVreg(out1);
  outputs[1] = g.DefineSameAsInputForVreg(out2, 2);

  Emit(kArm64Set, arraysize(outputs), outputs, arraysize(inputs), inputs);
}
#endif  // V8_ENABLE_WEBASSEMBLY

std::tuple<InstructionCode, ImmediateMode> GetLoadOpcodeAndImmediate(
    MemoryRepresentation loaded_rep, RegisterRepresentation result_rep) {
  // NOTE: The meaning of `loaded_rep` = `MemoryRepresentation::AnyTagged()` is
  // we are loading a compressed tagged field, while `result_rep` =
  // `RegisterRepresentation::Tagged()` refers to an uncompressed tagged value.
  switch (loaded_rep) {
    case MemoryRepresentation::Int8():
      DCHECK_EQ(result_rep, RegisterRepresentation::Word32());
      return {kArm64LdrsbW, kLoadStoreImm8};
    case MemoryRepresentation::Uint8():
      DCHECK_EQ(result_rep, RegisterRepresentation::Word32());
      return {kArm64Ldrb, kLoadStoreImm8};
    case MemoryRepresentation::Int16():
      DCHECK_EQ(result_rep, RegisterRepresentation::Word32());
      return {kArm64LdrshW, kLoadStoreImm16};
    case MemoryRepresentation::Uint16():
      DCHECK_EQ(result_rep, RegisterRepresentation::Word32());
      return {kArm64Ldrh, kLoadStoreImm16};
    case MemoryRepresentation::Int32():
    case MemoryRepresentation::Uint32():
      DCHECK_EQ(result_rep, RegisterRepresentation::Word32());
      return {kArm64LdrW, kLoadStoreImm32};
    case MemoryRepresentation::Int64():
    case MemoryRepresentation::Uint64():
      DCHECK_EQ(result_rep, RegisterRepresentation::Word64());
      return {kArm64Ldr, kLoadStoreImm64};
    case MemoryRepresentation::Float16():
      DCHECK_EQ(result_rep, RegisterRepresentation::Float32());
      return {kArm64LdrVh, kLoadStoreImm16};
    case MemoryRepresentation::Float32():
      DCHECK_EQ(result_rep, RegisterRepresentation::Float32());
      return {kArm64LdrVs, kLoadStoreImm32};
    case MemoryRepresentation::Float64():
      DCHECK_EQ(result_rep, RegisterRepresentation::Float64());
      return {kArm64LdrVd, kLoadStoreImm64};
#ifdef V8_COMPRESS_POINTERS
    case MemoryRepresentation::AnyTagged():
    case MemoryRepresentation::TaggedPointer():
      if (result_rep == RegisterRepresentation::Compressed()) {
        return {kArm64LdrW, kLoadStoreImm32};
      }
      DCHECK_EQ(result_rep, RegisterRepresentation::Tagged());
      return {kArm64LdrDecompressTagged, kLoadStoreImm32};
    case MemoryRepresentation::TaggedSigned():
      if (result_rep == RegisterRepresentation::Compressed()) {
        return {kArm64LdrW, kLoadStoreImm32};
      }
      DCHECK_EQ(result_rep, RegisterRepresentation::Tagged());
      return {kArm64LdrDecompressTaggedSigned, kLoadStoreImm32};
#else
    case MemoryRepresentation::AnyTagged():
    case MemoryRepresentation::TaggedPointer():
    case MemoryRepresentation::TaggedSigned():
      return {kArm64Ldr, kLoadStoreImm64};
#endif
    case MemoryRepresentation::AnyUncompressedTagged():
    case MemoryRepresentation::UncompressedTaggedPointer():
    case MemoryRepresentation::UncompressedTaggedSigned():
      DCHECK_EQ(result_rep, RegisterRepresentation::Tagged());
      return {kArm64Ldr, kLoadStoreImm64};
    case MemoryRepresentation::ProtectedPointer():
      CHECK(V8_ENABLE_SANDBOX_BOOL);
      DCHECK_EQ(result_rep, RegisterRepresentation::Tagged());
      // DecompressProtected starts with a plain 32-bit Ldr of the field, so
      // the usual (scaled or unscaled) 32-bit immediate offsets apply.
      return {kArm64LdrDecompressProtected, kLoadStoreImm32};
    case MemoryRepresentation::TrustedPointer():
      // Only LoadTrustedPointer uses this representation.
      UNREACHABLE();
    case MemoryRepresentation::SandboxedPointer():
      return {kArm64LdrDecodeSandboxedPointer, kLoadStoreImm64};
    case MemoryRepresentation::Simd128():
      return {kArm64LdrVq, kLoadStoreImm128};
    case MemoryRepresentation::Simd256():
      UNREACHABLE();
  }
}

void InstructionSelector::VisitLoad(OpIndex node) {
  InstructionCode opcode = kArchNop;
  ImmediateMode immediate_mode = kNoImmediate;
  auto load = load_view(node);
  MemoryRepresentation load_rep = load.ts_loaded_rep();
  std::tie(opcode, immediate_mode) =
      GetLoadOpcodeAndImmediate(load_rep, load.ts_result_rep());
  if (load.is_trapping()) {
    opcode |= AccessModeField::encode(kMemoryAccessTrapping);
  }
  Arm64OperandGenerator g(this);
  if (load_rep == MemoryRepresentation::Float16()) {
    // kArm64LdrVh loads raw bits, so convert f16 to f32 here.
    InstructionOperand temp = g.TempDoubleRegister();
    EmitLoad(this, node, opcode, temp, immediate_mode, load_rep);
    Emit(kArm64Float16ToFloat32, g.DefineAsRegister(node), temp);
  } else {
    EmitLoad(this, node, opcode, g.DefineAsRegister(node), immediate_mode,
             load_rep);
  }
}

void InstructionSelector::VisitTrappingLoad(OpIndex node) { VisitLoad(node); }

void InstructionSelector::VisitStorePair(OpIndex node) {
  Arm64OperandGenerator g(this);
  UNIMPLEMENTED();
}

void InstructionSelector::VisitStore(OpIndex node) {
  StoreView store_view = this->store_view(node);
  DCHECK_EQ(store_view.displacement(), 0);
  WriteBarrierKind write_barrier_kind =
      store_view.stored_rep().write_barrier_kind();
  const MemoryRepresentation store_rep = store_view.ts_stored_rep();
  const MachineRepresentation representation =
      store_view.stored_rep().representation();

  Arm64OperandGenerator g(this);

  DCHECK_IMPLIES(write_barrier_kind == kSkippedWriteBarrier,
                 v8_flags.verify_write_barriers);

  // TODO(arm64): I guess this could be done in a better way.
  if (write_barrier_kind != kNoWriteBarrier &&
      !v8_flags.disable_write_barriers) {
    DCHECK(CanBeTaggedOrCompressedOrTrustedPointer(representation) ||
           (write_barrier_kind == kSkippedWriteBarrier &&
            representation == MachineRepresentation::kTaggedSigned));
    AddressingMode addressing_mode;
    InstructionOperand inputs[5];
    size_t input_count = 0;
    inputs[input_count++] = g.UseUniqueRegister(store_view.base());
    // OutOfLineRecordWrite uses the index in an add or sub instruction, but we
    // can trust the assembler to generate extra instructions if the index does
    // not fit into add or sub. So here only check the immediate for a store.
    OpIndex index = store_view.index().value();
    if (g.CanBeImmediate(index, COMPRESS_POINTERS_BOOL ? kLoadStoreImm32
                                                       : kLoadStoreImm64)) {
      inputs[input_count++] = g.UseImmediate(index);
      addressing_mode = kMode_MRI;
    } else {
      inputs[input_count++] = g.UseUniqueRegister(index);
      addressing_mode = kMode_MRR;
    }
    inputs[input_count++] = g.UseUniqueRegister(store_view.value());
    InstructionCode code;
    if (store_rep == MemoryRepresentation::TrustedPointer()) {
      DCHECK(write_barrier_kind == kTrustedPointerWriteBarrier ||
             write_barrier_kind == kSkippedWriteBarrier);
      // In this case we need to add the TrustedPointerTag as additional input.
      code = write_barrier_kind == kSkippedWriteBarrier
                 ? kArchStoreTrustedSkippedWriteBarrier
                 : kArchStoreTrustedWithWriteBarrier;
      code |=
          RecordWriteModeField::encode(RecordWriteMode::kValueIsTrustedPointer);
      TrustedPointerTag tag = store_view.trusted_pointer_tag();
      inputs[input_count++] = g.UseImmediate64(static_cast<int64_t>(tag));
    } else if (write_barrier_kind == kSkippedWriteBarrier) {
      code = kArchStoreSkippedWriteBarrier;
      code |= CheckSmiField::encode(representation ==
                                    MachineRepresentation::kTaggedSigned);
    } else {
      code = kArchStoreWithWriteBarrier;
      const RecordWriteMode record_write_mode =
          WriteBarrierKindToRecordWriteMode(write_barrier_kind);
      code |= RecordWriteModeField::encode(record_write_mode);
    }
    code |= AddressingModeField::encode(addressing_mode);
    if (store_view.access_kind() == MemoryAccessKind::kTrapping) {
      code |= AccessModeField::encode(kMemoryAccessTrapping);
    }
    InstructionOperand temps[1];
    size_t temp_count = 0;
    // The inline Smi check doesn't need a scratch register.
    if (write_barrier_kind == kSkippedWriteBarrier &&
        !CheckSmiField::decode(code)) {
      temps[temp_count++] = g.TempRegister();
    }
    Emit(code, 0, nullptr, input_count, inputs, temp_count, temps);
    return;
  }

  InstructionOperand inputs[4];
  size_t input_count = 0;

  InstructionCode opcode;
  ImmediateMode immediate_mode;
  std::tie(opcode, immediate_mode) =
      GetStoreOpcodeAndImmediate(store_rep, false);

  InstructionOperand value_operand =
      g.UseRegisterOrImmediateZero(store_view.value());
  if (store_rep == MemoryRepresentation::Float16()) {
    // kArm64StrVh stores raw bits, so convert f32 to f16 here (except for +0).
    if (value_operand.IsImmediate()) {
      opcode = kArm64Strh;
      value_operand = g.TempImmediate(0);
    } else {
      InstructionOperand converted_value = g.TempDoubleRegister();
      Emit(kArm64Float32ToFloat16, converted_value, value_operand);
      value_operand = converted_value;
    }
  }

  if (v8_flags.enable_unconditional_write_barriers) {
    if (CanBeTaggedOrCompressedPointer(representation)) {
      write_barrier_kind = kFullWriteBarrier;
    }
  }

  std::optional<ExternalReference> external_base;
    ExternalReference value;
    if (this->MatchExternalConstant(store_view.base(), &value)) {
      external_base = value;
    }

  std::optional<int64_t> constant_index;
  if (store_view.index().valid()) {
    OpIndex index = store_view.index().value();
    constant_index = g.GetOptionalIntegerConstant(index);
  }
  if (external_base.has_value() && constant_index.has_value() &&
      CanAddressRelativeToRootsRegister(*external_base)) {
    ptrdiff_t const delta =
        *constant_index +
        MacroAssemblerBase::RootRegisterOffsetForExternalReference(
            isolate(), *external_base);
    if (is_int32(delta)) {
      input_count = 2;
      InstructionOperand inputs[2];
      inputs[0] = value_operand;
      inputs[1] = g.UseImmediate(static_cast<int32_t>(delta));
      opcode |= AddressingModeField::encode(kMode_Root);
      Emit(opcode, 0, nullptr, input_count, inputs);
      return;
    }
  }

  OpIndex base = store_view.base();
  OpIndex index = store_view.index().value();

  inputs[input_count++] = value_operand;

  if (Is<LoadRootRegisterOp>(base)) {
    inputs[input_count++] = g.UseImmediate(index);
    opcode |= AddressingModeField::encode(kMode_Root);
    Emit(opcode, 0, nullptr, input_count, inputs);
    return;
  }

  if (g.CanBeImmediate(index, immediate_mode)) {
    inputs[input_count++] = g.UseRegister(base);
    inputs[input_count++] = g.UseImmediate(index);
    opcode |= AddressingModeField::encode(kMode_MRI);
  } else if (AddressingMode mode = TryMatchLoadStoreShift(
                 &g, this, store_rep, node, base, index, &inputs[input_count],
                 &inputs[input_count + 1], &inputs[input_count + 2]);
             mode != kMode_None) {
    input_count += 3;
    opcode |= AddressingModeField::encode(mode);
  } else {
    inputs[input_count++] = g.UseRegister(base);
    inputs[input_count++] = g.UseRegister(index);
    opcode |= AddressingModeField::encode(kMode_MRR);
  }

  if (store_view.access_kind() == MemoryAccessKind::kTrapping) {
    opcode |= AccessModeField::encode(kMemoryAccessTrapping);
  }

  Emit(opcode, 0, nullptr, input_count, inputs);
}

void InstructionSelector::VisitTrappingStore(OpIndex node) { VisitStore(node); }

void InstructionSelector::VisitSimd128ReverseBytes(OpIndex node) {
  UNREACHABLE();
}

// Architecture supports unaligned access, therefore VisitLoad is used instead
void InstructionSelector::VisitUnalignedLoad(OpIndex node) { UNREACHABLE(); }

// Architecture supports unaligned access, therefore VisitStore is used instead
void InstructionSelector::VisitUnalignedStore(OpIndex node) { UNREACHABLE(); }

namespace turboshaft {

using compare_chain::CompareChainNode;
using compare_chain::CompareSequence;

static InstructionCode Arm64GetCmpOpcode(RegisterRepresentation rep,
                                         bool is_test) {
  DCHECK(!is_test);  // ARM64 doesn't use TEST pattern in compare chains.
  switch (rep.MapTaggedToWord().value()) {
    case RegisterRepresentation::Word32():
      return kArm64Cmp32;
    case RegisterRepresentation::Word64():
      return kArm64Cmp;
    case RegisterRepresentation::Float32():
      return kArm64Float32Cmp;
    case RegisterRepresentation::Float64():
      return kArm64Float64Cmp;
    default:
      UNREACHABLE();
  }
}

static bool IsFloatCmp(InstructionCode opcode) {
  return opcode == kArm64Float32Cmp || opcode == kArm64Float64Cmp;
}

// ARM64-specific: ccmp has a much smaller immediate range (5-bit) than cmp
// (12-bit), so swap the initial cmp/ccmp pair if the ccmp operand's immediate
// could be used by cmp but not by ccmp.
static void Arm64AdjustInitialOrder(const CompareChainNode*& lhs,
                                    const CompareChainNode*& rhs,
                                    InstructionSelector* selector) {
  Arm64OperandGenerator g(selector);
  OpIndex cmp_right = selector->Get(lhs->node()).input(1);
  OpIndex ccmp_right = selector->Get(rhs->node()).input(1);
  if (g.CanBeImmediate(cmp_right, kConditionalCompareImm) &&
      !g.CanBeImmediate(ccmp_right, kConditionalCompareImm)) {
    // If the ccmp could use the cmp immediate, swap them.
    std::swap(lhs, rhs);
  } else if (g.CanBeImmediate(ccmp_right, kArithmeticImm) &&
             !g.CanBeImmediate(ccmp_right, kConditionalCompareImm)) {
    // If the ccmp can't use its immediate, but a cmp could, swap them.
    std::swap(lhs, rhs);
  }
}

// ARM64-specific: swap ccmp lhs/rhs if lhs is a small immediate so it can
// be encoded as an immediate operand.
static void Arm64AdjustCcmpOperands(OpIndex& ccmp_lhs, OpIndex& ccmp_rhs,
                                    FlagsCondition& user_condition,
                                    FlagsCondition& default_flags,
                                    InstructionSelector* selector) {
  Arm64OperandGenerator g(selector);
  if (g.CanBeImmediate(ccmp_lhs, kConditionalCompareImm)) {
    user_condition = CommuteFlagsCondition(user_condition);
    default_flags = CommuteFlagsCondition(default_flags);
    std::swap(ccmp_lhs, ccmp_rhs);
  }
}

static void VisitCompareChain(InstructionSelector* selector, OpIndex left_node,
                              OpIndex right_node, RegisterRepresentation rep,
                              InstructionCode opcode,
                              ImmediateMode operand_mode,
                              FlagsContinuation* cont) {
  DCHECK(cont->IsConditionalTrap() || cont->IsConditionalBranch());
  Arm64OperandGenerator g(selector);
  constexpr uint32_t kMaxFlagSetInputs = 2;
  constexpr uint32_t kMaxCcmpOperands =
      FlagsContinuation::kMaxCompareChainSize * kNumCcmpOperands;
  constexpr uint32_t kExtraCcmpInputs = 2;
  constexpr uint32_t kMaxInputs =
      kMaxFlagSetInputs + kMaxCcmpOperands + kExtraCcmpInputs;
  InstructionOperand inputs[kMaxInputs];
  size_t input_count = 0;

  if (g.CanBeImmediate(right_node, operand_mode)) {
    inputs[input_count++] = g.UseRegister(left_node);
    inputs[input_count++] = g.UseImmediate(right_node);
  } else {
    inputs[input_count++] = g.UseRegisterOrImmediateZero(left_node);
    inputs[input_count++] = g.UseRegister(right_node);
  }

  auto& compares = cont->compares();
  for (unsigned i = 0; i < cont->num_conditional_compares(); ++i) {
    auto compare = compares[i];
    inputs[input_count + kCcmpOffsetOfOpcode] = g.TempImmediate(compare.code);
    inputs[input_count + kCcmpOffsetOfLhs] = g.UseRegisterAtEnd(compare.lhs);
    if ((compare.code == kArm64Cmp32 || compare.code == kArm64Cmp) &&
        g.CanBeImmediate(compare.rhs, kConditionalCompareImm)) {
      inputs[input_count + kCcmpOffsetOfRhs] = g.UseImmediate(compare.rhs);
    } else {
      inputs[input_count + kCcmpOffsetOfRhs] = g.UseRegisterAtEnd(compare.rhs);
    }
    inputs[input_count + kCcmpOffsetOfDefaultFlags] =
        g.TempImmediate(compare.default_flags);
    inputs[input_count + kCcmpOffsetOfCompareCondition] =
        g.TempImmediate(compare.compare_condition);
    input_count += kNumCcmpOperands;
  }
  inputs[input_count++] = g.TempImmediate(cont->final_condition());
  inputs[input_count++] =
      g.TempImmediate(static_cast<int32_t>(cont->num_conditional_compares()));

  DCHECK_GE(arraysize(inputs), input_count);

  selector->EmitWithContinuation(opcode, 0, nullptr, input_count, inputs, cont);
}

static bool TryMatchConditionalCompareChain(InstructionSelector* selector,
                                            Zone* zone, OpIndex node,
                                            FlagsContinuation* cont) {
  if (!cont->IsBranch() && !cont->IsTrap()) return false;
  DCHECK(cont->condition() == kNotEqual || cont->condition() == kEqual);

  CompareSequence sequence;
  FlagsCondition condition;
  if (!compare_chain::TryBuildConditionalCompareChain(
          selector, zone, node, cont, &sequence, &condition, Arm64GetCmpOpcode,
          /*supports_float_cmp=*/true, /*supports_test_pattern=*/false,
          Arm64AdjustInitialOrder, Arm64AdjustCcmpOperands)) {
    return false;
  }

  FlagsContinuation new_cont =
      cont->IsBranch() ? FlagsContinuation::ForConditionalBranch(
                             sequence.ccmps(), sequence.num_ccmps(), condition,
                             cont->true_block(), cont->false_block())
                       : FlagsContinuation::ForConditionalTrap(
                             sequence.ccmps(), sequence.num_ccmps(), condition,
                             cont->trap_id());

  ImmediateMode imm_mode =
      IsFloatCmp(sequence.opcode()) ? kNoImmediate : kArithmeticImm;
  VisitCompareChain(selector, sequence.left(), sequence.right(),
                    selector->Get(sequence.cmp()).Cast<ComparisonOp>().rep,
                    sequence.opcode(), imm_mode, &new_cont);

  return true;
}

}  // end namespace turboshaft

// Per-arch ccmp cascade hooks (driven by TryCascadeCcmpFuseOrEmit in
// instruction-selector.cc). ccmp is native on ARM64, so always available.
bool InstructionSelector::SupportsCcmpBranchCascade() const { return true; }

bool InstructionSelector::CcmpCascadeConstantOk(OpIndex node,
                                                bool is_ccmp_operand) {
  // Gate on the range each operand is actually emitted with: ccmp's immediate
  // range is much narrower than cmp's. A constant in between would be emitted
  // as a register by VisitCompareChain, but the now-dead fused block never
  // materializes it (use without a definition).
  Arm64OperandGenerator g(this);
  return g.CanBeImmediate(
      node, is_ccmp_operand ? kConditionalCompareImm : kArithmeticImm);
}

InstructionCode InstructionSelector::CcmpCmpOpcode(
    RegisterRepresentation rep) const {
  return Arm64GetCmpOpcode(rep, /*is_test=*/false);
}

void InstructionSelector::EmitCcmpCompareChain(
    compare_chain::CompareSequence& sequence, RegisterRepresentation rep,
    FlagsContinuation* cont) {
  VisitCompareChain(this, sequence.left(), sequence.right(), rep,
                    sequence.opcode(), kArithmeticImm, cont);
}

static void VisitLogical(InstructionSelector* selector, Zone* zone,
                         OpIndex node, WordRepresentation rep,
                         ArchOpcode opcode, bool left_can_cover,
                         bool right_can_cover, ImmediateMode imm_mode) {
  Arm64OperandGenerator g(selector);
  const WordBinopOp& logical_op = selector->Get(node).Cast<WordBinopOp>();
  const Operation& lhs = selector->Get(logical_op.left());
  const Operation& rhs = selector->Get(logical_op.right());

  // Map instruction to equivalent operation with inverted right input.
  ArchOpcode inv_opcode = opcode;
  switch (opcode) {
    case kArm64And32:
      inv_opcode = kArm64Bic32;
      break;
    case kArm64And:
      inv_opcode = kArm64Bic;
      break;
    case kArm64Or32:
      inv_opcode = kArm64Orn32;
      break;
    case kArm64Or:
      inv_opcode = kArm64Orn;
      break;
    case kArm64Eor32:
      inv_opcode = kArm64Eon32;
      break;
    case kArm64Eor:
      inv_opcode = kArm64Eon;
      break;
    default:
      UNREACHABLE();
  }

  // Select Logical(y, ~x) for Logical(Xor(x, -1), y).
  if (lhs.Is<Opmask::kBitwiseXor>() && left_can_cover) {
    const WordBinopOp& xor_op = lhs.Cast<WordBinopOp>();
    int64_t xor_rhs_val;
    if (selector->MatchSignedIntegralConstant(xor_op.right(), &xor_rhs_val) &&
        xor_rhs_val == -1) {
      // TODO(all): support shifted operand on right.
      selector->Emit(inv_opcode, g.DefineAsRegister(node),
                     g.UseRegister(logical_op.right()),
                     g.UseRegister(xor_op.left()));
      return;
    }
  }

  // Select Logical(x, ~y) for Logical(x, Xor(y, -1)).
  if (rhs.Is<Opmask::kBitwiseXor>() && right_can_cover) {
    const WordBinopOp& xor_op = rhs.Cast<WordBinopOp>();
    int64_t xor_rhs_val;
    if (selector->MatchSignedIntegralConstant(xor_op.right(), &xor_rhs_val) &&
        xor_rhs_val == -1) {
      // TODO(all): support shifted operand on right.
      selector->Emit(inv_opcode, g.DefineAsRegister(node),
                     g.UseRegister(logical_op.left()),
                     g.UseRegister(xor_op.left()));
      return;
    }
  }

  int64_t xor_rhs_val;
  if (logical_op.Is<Opmask::kBitwiseXor>() &&
      selector->MatchSignedIntegralConstant(logical_op.right(), &xor_rhs_val) &&
      xor_rhs_val == -1) {
    const WordBinopOp& xor_op = logical_op.Cast<Opmask::kBitwiseXor>();
    bool is32 = rep == WordRepresentation::Word32();
    ArchOpcode opcode = is32 ? kArm64Not32 : kArm64Not;
    selector->Emit(opcode, g.DefineAsRegister(node),
                   g.UseRegister(xor_op.left()));
  } else {
    VisitBinop(selector, node, rep, opcode, imm_mode);
  }
}

namespace {

// Try to fold a left shift and a mask into a single bitfield-insert
// instruction.
template <int bit_length>
  requires(bit_length == 32 || bit_length == 64)
bool TryEmitUbfiz(InstructionSelector* selector, Arm64OperandGenerator& g,
                  OpIndex node, const WordBinopOp& bitwise_and,
                  ArchOpcode lsl_opcode, ArchOpcode ubfiz_opcode) {
  using Int = std::conditional_t<bit_length == 32, uint32_t, uint64_t>;

  constexpr turboshaft::RegisterRepresentation kRep =
      bit_length == 32 ? turboshaft::RegisterRepresentation::Word32()
                       : turboshaft::RegisterRepresentation::Word64();
  constexpr Int kBitLengthMask = bit_length - 1;

  DCHECK_EQ(node, selector->Index(bitwise_and));
  const Operation& lhs = selector->Get(bitwise_and.left());

  Int mask;
  if (lhs.Is<Opmask::kShiftLeft>() && lhs.Cast<ShiftOp>().rep == kRep &&
      selector->CanCover(node, bitwise_and.left()) &&
      selector->MatchUnsignedIntegralConstant(bitwise_and.right(), &mask)) {
    Int mask_width = base::bits::CountPopulation(mask);
    Int mask_trailing_zeros = base::bits::CountTrailingZeros(mask);
    Int mask_msb = base::bits::CountLeadingZeros(mask);

    // The mask must be contiguous.
    if (mask_width == 0 || mask_width == bit_length ||
        (mask_msb + mask_width + mask_trailing_zeros != bit_length)) {
      return false;
    }

    // Select Ubfiz or Lsl for And(Shl(x, imm), mask) where the shift amount
    // exactly aligns with the trailing zeros of the contiguous mask.
    const ShiftOp& shift = lhs.Cast<ShiftOp>();
    int32_t shift_by;

    if (selector->MatchIntegralWord32Constant(shift.right(), &shift_by) &&
        static_cast<Int>(shift_by & kBitLengthMask) == mask_trailing_zeros) {
      // If the mask width covers all bits left over after the shift, the
      // AND operation is redundant. We can just emit a standard left shift.
      if (mask_width + mask_trailing_zeros >= bit_length) {
        selector->Emit(
            lsl_opcode, g.DefineAsRegister(node), g.UseRegister(shift.left()),
            g.UseImmediate(static_cast<int32_t>(mask_trailing_zeros)));
      } else {
        // Otherwise, emit a bitfield-insert instruction to perform the shift
        // and apply the mask width, leaving the remaining upper bits as zeros.
        selector->Emit(
            ubfiz_opcode, g.DefineAsRegister(node), g.UseRegister(shift.left()),
            g.UseImmediate(static_cast<int32_t>(mask_trailing_zeros)),
            g.UseImmediate(static_cast<int32_t>(mask_width)));
      }
      return true;
    }
  }
  return false;
}

// Try to fold a mask and a left shift into a single bitfield-insert
// instruction.
template <int bit_length>
  requires(bit_length == 32 || bit_length == 64)
bool TryEmitUbfiz(InstructionSelector* selector, Arm64OperandGenerator& g,
                  OpIndex node, const ShiftOp& shift_op, ArchOpcode lsl_opcode,
                  ArchOpcode ubfiz_opcode) {
  using Int = std::conditional_t<bit_length == 32, uint32_t, uint64_t>;

  constexpr turboshaft::RegisterRepresentation kRep =
      bit_length == 32 ? turboshaft::RegisterRepresentation::Word32()
                       : turboshaft::RegisterRepresentation::Word64();

  DCHECK_EQ(node, selector->Index(shift_op));
  const Operation& lhs = selector->Get(shift_op.left());

  Int shift_by;
  if (lhs.Is<Opmask::kBitwiseAnd>() && lhs.Cast<WordBinopOp>().rep == kRep &&
      selector->CanCover(node, shift_op.left()) &&
      selector->MatchUnsignedIntegralConstant(shift_op.right(), &shift_by) &&
      base::IsInRange(shift_by, static_cast<Int>(1),
                      static_cast<Int>(bit_length - 1))) {
    const WordBinopOp& bitwise_and = lhs.Cast<WordBinopOp>();
    Int mask;
    if (selector->MatchUnsignedIntegralConstant(bitwise_and.right(), &mask)) {
      Int mask_width = base::bits::CountPopulation(mask);
      Int mask_msb = base::bits::CountLeadingZeros(mask);

      if (mask_width != 0 && (mask_msb + mask_width == bit_length)) {
        // The mask must be contiguous and starting from the least-significant
        // bit.
        DCHECK_EQ(0u, base::bits::CountTrailingZeros(mask));
        if (shift_by + mask_width >= bit_length) {
          // If the mask is contiguous and reaches or extends beyond the top
          // bit, only the shift is needed.
          selector->Emit(lsl_opcode, g.DefineAsRegister(node),
                         g.UseRegister(bitwise_and.left()),
                         g.UseImmediate(static_cast<int32_t>(shift_by)));
        } else {
          // Select Ubfiz for Shl(And(x, mask), imm) where the mask is
          // contiguous, and the shift immediate non-zero.
          selector->Emit(ubfiz_opcode, g.DefineAsRegister(node),
                         g.UseRegister(bitwise_and.left()),
                         g.UseImmediate(static_cast<int32_t>(shift_by)),
                         g.UseImmediate(static_cast<int32_t>(mask_width)));
        }
        return true;
      }
    }
  }
  return false;
}

// Try to fold a right shift and a mask into a single bitfield-extract
// instruction (Ubfx).
template <int bit_length>
  requires(bit_length == 32 || bit_length == 64)
bool TryEmitUbfx(InstructionSelector* selector, Arm64OperandGenerator& g,
                 OpIndex node, const WordBinopOp& bitwise_and,
                 ArchOpcode ubfx_opcode) {
  using Int = std::conditional_t<bit_length == 32, uint32_t, uint64_t>;

  constexpr auto kRep = bit_length == 32
                            ? turboshaft::RegisterRepresentation::Word32()
                            : turboshaft::RegisterRepresentation::Word64();
  constexpr Int kBitLengthMask = bit_length - 1;

  DCHECK_EQ(node, selector->Index(bitwise_and));
  const Operation& lhs = selector->Get(bitwise_and.left());

  Int mask;
  if (lhs.Is<ShiftOp>() && lhs.Cast<ShiftOp>().rep == kRep &&
      selector->CanCover(node, bitwise_and.left()) &&
      selector->MatchUnsignedIntegralConstant(bitwise_and.right(), &mask)) {
    const auto& shift = lhs.Cast<ShiftOp>();
    bool is_shr =
        (shift.kind == ShiftOp::Kind::kShiftRightLogical ||
         shift.kind == ShiftOp::Kind::kShiftRightArithmetic ||
         shift.kind == ShiftOp::Kind::kShiftRightArithmeticShiftOutZeros);
    if (!is_shr) {
      return false;
    }

    Int mask_width = base::bits::CountPopulation(mask);
    Int mask_msb = base::bits::CountLeadingZeros(mask);
    if (mask_width != 0 && mask_width != bit_length &&
        (mask_msb + mask_width == bit_length)) {
      // The mask must be contiguous, and occupy the least-significant bits.
      DCHECK_EQ(0u, base::bits::CountTrailingZeros(mask));

      int64_t shift_by;
      if (selector->MatchSignedIntegralConstant(shift.right(), &shift_by)) {
        // For arithmetic right shifts, we can only use ubfx if the mask does
        // not include any of the sign bits introduced by the shift.
        bool is_arithmetic =
            (shift.kind == ShiftOp::Kind::kShiftRightArithmetic ||
             shift.kind == ShiftOp::Kind::kShiftRightArithmeticShiftOutZeros);
        uint32_t lsb = static_cast<uint32_t>(shift_by & kBitLengthMask);
        if (is_arithmetic && lsb + mask_width > bit_length) {
          return false;
        }

        // Ubfx cannot extract bits past the register size, however since
        // shifting the original value would have introduced some zeros we can
        // still use ubfx with a smaller mask and the remaining bits will be
        // zeros.
        if (lsb + mask_width > bit_length) {
          mask_width = bit_length - lsb;
        }

        selector->Emit(ubfx_opcode, g.DefineAsRegister(node),
                       g.UseRegister(shift.left()),
                       g.UseImmediateOrTemp(shift.right(), lsb),
                       g.TempImmediate(static_cast<int32_t>(mask_width)));
        return true;
      }
    }
  }
  return false;
}

}  // namespace

void InstructionSelector::VisitWord32And(OpIndex node) {
  Arm64OperandGenerator g(this);
  const WordBinopOp& bitwise_and =
      this->Get(node).Cast<Opmask::kWord32BitwiseAnd>();
  if (TryEmitUbfx<32>(this, g, node, bitwise_and, kArm64Ubfx32)) {
    return;
  }

  if (TryEmitUbfiz<32>(this, g, node, bitwise_and, kArm64Lsl32,
                       kArm64Ubfiz32)) {
    return;
  }

  VisitLogical(this, zone(), node, bitwise_and.rep, kArm64And32,
               CanCover(node, bitwise_and.left()),
               CanCover(node, bitwise_and.right()), kLogical32Imm);
}

void InstructionSelector::VisitWord64And(OpIndex node) {
  Arm64OperandGenerator g(this);

  const WordBinopOp& bitwise_and = Get(node).Cast<Opmask::kWord64BitwiseAnd>();
  if (TryEmitUbfx<64>(this, g, node, bitwise_and, kArm64Ubfx)) {
    return;
  }

  if (TryEmitUbfiz<64>(this, g, node, bitwise_and, kArm64Lsl, kArm64Ubfiz)) {
    return;
  }

  VisitLogical(this, zone(), node, bitwise_and.rep, kArm64And,
               CanCover(node, bitwise_and.left()),
               CanCover(node, bitwise_and.right()), kLogical64Imm);
}

void InstructionSelector::VisitWord32Or(OpIndex node) {
  const WordBinopOp& op = this->Get(node).template Cast<WordBinopOp>();
  VisitLogical(this, zone(), node, op.rep, kArm64Or32,
               CanCover(node, op.left()), CanCover(node, op.right()),
               kLogical32Imm);
}

void InstructionSelector::VisitWord64Or(OpIndex node) {
  const WordBinopOp& op = this->Get(node).template Cast<WordBinopOp>();
  VisitLogical(this, zone(), node, op.rep, kArm64Or, CanCover(node, op.left()),
               CanCover(node, op.right()), kLogical64Imm);
}

void InstructionSelector::VisitWord32Xor(OpIndex node) {
  const WordBinopOp& op = this->Get(node).template Cast<WordBinopOp>();
  VisitLogical(this, zone(), node, op.rep, kArm64Eor32,
               CanCover(node, op.left()), CanCover(node, op.right()),
               kLogical32Imm);
}

void InstructionSelector::VisitWord64Xor(OpIndex node) {
  const WordBinopOp& op = this->Get(node).template Cast<WordBinopOp>();
  VisitLogical(this, zone(), node, op.rep, kArm64Eor, CanCover(node, op.left()),
               CanCover(node, op.right()), kLogical64Imm);
}

void InstructionSelector::VisitWord32Shl(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ShiftOp& shift_op = Get(node).Cast<ShiftOp>();
  if (TryEmitUbfiz<32>(this, g, node, shift_op, kArm64Lsl32, kArm64Ubfiz32)) {
    return;
  }
  VisitRRO(this, kArm64Lsl32, node, kShift32Imm);
}

void InstructionSelector::VisitWord64Shl(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ShiftOp& shift_op = this->Get(node).template Cast<ShiftOp>();
  const Operation& lhs = this->Get(shift_op.left());
  const Operation& rhs = this->Get(shift_op.right());

  if (TryEmitUbfiz<64>(this, g, node, shift_op, kArm64Lsl, kArm64Ubfiz)) {
    return;
  }

  if ((lhs.Is<Opmask::kChangeInt32ToInt64>() ||
       lhs.Is<Opmask::kChangeUint32ToUint64>()) &&
      rhs.Is<Opmask::kWord32Constant>()) {
    int64_t shift_by = rhs.Cast<ConstantOp>().signed_integral();
    if (base::IsInRange(shift_by, 32, 63) && CanCover(node, shift_op.left())) {
      // There's no need to sign/zero-extend to 64-bit if we shift out the
      // upper 32 bits anyway.
      Emit(kArm64Lsl, g.DefineAsRegister(node),
           g.UseRegister(lhs.Cast<ChangeOp>().input()),
           g.UseImmediate64(shift_by));
      return;
    }
    if (base::IsInRange(shift_by, 1, 31) && CanCover(node, shift_op.left())) {
      // A bitfield insert (sbfiz/ubfiz) sign/zero-extends the low 32 bits of
      // the input and shifts them into place in a single instruction.
      Emit(lhs.Is<Opmask::kChangeInt32ToInt64>() ? kArm64Sbfiz : kArm64Ubfiz,
           g.DefineAsRegister(node),
           g.UseRegister(lhs.Cast<ChangeOp>().input()),
           g.UseImmediate(static_cast<int32_t>(shift_by)), g.UseImmediate(32));
      return;
    }
  }
  VisitRRO(this, kArm64Lsl, node, kShift64Imm);
}

void InstructionSelector::VisitStackPointerGreaterThan(
    OpIndex node, FlagsContinuation* cont) {
  StackCheckKind kind;
  OpIndex value;
  const auto& op = this->turboshaft_graph()
                       ->Get(node)
                       .template Cast<StackPointerGreaterThanOp>();
  kind = op.kind;
  value = op.stack_limit();
  InstructionCode opcode =
      kArchStackPointerGreaterThan |
      StackCheckField::encode(static_cast<StackCheckKind>(kind));

  Arm64OperandGenerator g(this);

  // No outputs.
  InstructionOperand* const outputs = nullptr;
  const int output_count = 0;

  // Applying an offset to this stack check requires a temp register. Offsets
  // are only applied to the first stack check. If applying an offset, we must
  // ensure the input and temp registers do not alias, thus kUniqueRegister.
  InstructionOperand temps[] = {g.TempRegister()};
  const bool has_offset =
      kind == StackCheckKind::kJSFunctionEntry || kind == StackCheckKind::kWasm;
  const int temp_count = has_offset ? 1 : 0;
  const auto register_mode = has_offset ? OperandGenerator::kUniqueRegister
                                        : OperandGenerator::kRegister;

  InstructionOperand inputs[] = {g.UseRegisterWithMode(value, register_mode)};
  static constexpr int input_count = arraysize(inputs);

  EmitWithContinuation(opcode, output_count, outputs, input_count, inputs,
                       temp_count, temps, cont);
}

namespace {

bool TryEmitBitfieldExtract32(InstructionSelector* selector, OpIndex node) {
  Arm64OperandGenerator g(selector);
  const ShiftOp& shift = selector->Get(node).Cast<ShiftOp>();
  const Operation& lhs = selector->Get(shift.left());
  if (selector->CanCover(node, shift.left()) &&
      lhs.Is<Opmask::kWord32ShiftLeft>()) {
    // Select Ubfx or Sbfx for (x << (K & 0x1F)) OP (K & 0x1F), where
    // OP is >>> or >> and (K & 0x1F) != 0.
    const ShiftOp& lhs_shift = lhs.Cast<ShiftOp>();
    int64_t lhs_shift_by_constant, shift_by_constant;
    if (selector->MatchSignedIntegralConstant(lhs_shift.right(),
                                              &lhs_shift_by_constant) &&
        selector->MatchSignedIntegralConstant(shift.right(),
                                              &shift_by_constant) &&
        (lhs_shift_by_constant & 0x1F) != 0 &&
        (lhs_shift_by_constant & 0x1F) == (shift_by_constant & 0x1F)) {
      DCHECK(shift.Is<Opmask::kWord32ShiftRightArithmetic>() ||
             shift.Is<Opmask::kWord32ShiftRightArithmeticShiftOutZeros>() ||
             shift.Is<Opmask::kWord32ShiftRightLogical>());

      ArchOpcode opcode = shift.kind == ShiftOp::Kind::kShiftRightLogical
                              ? kArm64Ubfx32
                              : kArm64Sbfx32;

      int right_val = shift_by_constant & 0x1F;
      DCHECK_NE(right_val, 0);

      selector->Emit(opcode, g.DefineAsRegister(node),
                     g.UseRegister(lhs_shift.left()), g.TempImmediate(0),
                     g.TempImmediate(32 - right_val));
      return true;
    }
  }
  return false;
}

}  // namespace
void InstructionSelector::VisitWord32Shr(OpIndex node) {
  const ShiftOp& shift = Get(node).Cast<ShiftOp>();
  const Operation& lhs = Get(shift.left());
  uint64_t constant_right;
  const bool right_is_constant =
      MatchUnsignedIntegralConstant(shift.right(), &constant_right);
  if (lhs.Is<Opmask::kWord32BitwiseAnd>() && right_is_constant) {
    uint32_t lsb = constant_right & 0x1F;
    const WordBinopOp& bitwise_and = lhs.Cast<WordBinopOp>();
    uint32_t constant_bitmask;
    if (MatchIntegralWord32Constant(bitwise_and.right(), &constant_bitmask) &&
        constant_bitmask != 0) {
      // Select Ubfx for Shr(And(x, mask), imm) where the result of the mask is
      // shifted into the least-significant bits.
      uint32_t mask = (constant_bitmask >> lsb) << lsb;
      unsigned mask_width = base::bits::CountPopulation(mask);
      unsigned mask_msb = base::bits::CountLeadingZeros32(mask);
      if ((mask_msb + mask_width + lsb) == 32) {
        Arm64OperandGenerator g(this);
        DCHECK_EQ(lsb, base::bits::CountTrailingZeros32(mask));
        Emit(kArm64Ubfx32, g.DefineAsRegister(node),
             g.UseRegister(bitwise_and.left()),
             g.UseImmediateOrTemp(shift.right(), lsb),
             g.TempImmediate(mask_width));
        return;
      }
    }
  } else if (TryEmitBitfieldExtract32(this, node)) {
    return;
  }

  if (lhs.Is<Opmask::kWord32UnsignedMulOverflownBits>() && right_is_constant &&
      CanCover(node, shift.left())) {
    // Combine this shift with the multiply and shift that would be generated
    // by Uint32MulHigh.
    Arm64OperandGenerator g(this);
    const WordBinopOp& mul = lhs.Cast<WordBinopOp>();
    int shift_by = constant_right & 0x1F;
    InstructionOperand const smull_operand = g.TempRegister();
    Emit(kArm64Umull, smull_operand, g.UseRegister(mul.left()),
         g.UseRegister(mul.right()));
    Emit(kArm64Lsr, g.DefineAsRegister(node), smull_operand,
         g.TempImmediate(32 + shift_by));
    return;
  }

  VisitRRO(this, kArm64Lsr32, node, kShift32Imm);
}

void InstructionSelector::VisitWord64Shr(OpIndex node) {
  const ShiftOp& op = Get(node).Cast<ShiftOp>();
  const Operation& lhs = Get(op.left());
  if (uint64_t constant; lhs.Is<Opmask::kWord64BitwiseAnd>() &&
                         MatchUnsignedIntegralConstant(op.right(), &constant)) {
    uint32_t lsb = constant & 0x3F;
    const WordBinopOp& bitwise_and = lhs.Cast<WordBinopOp>();
    uint64_t constant_and_rhs;
    if (MatchIntegralWord64Constant(bitwise_and.right(), &constant_and_rhs) &&
        constant_and_rhs != 0) {
      // Select Ubfx for Shr(And(x, mask), imm) where the result of the mask is
      // shifted into the least-significant bits.
      uint64_t mask = static_cast<uint64_t>(constant_and_rhs >> lsb) << lsb;
      unsigned mask_width = base::bits::CountPopulation(mask);
      unsigned mask_msb = base::bits::CountLeadingZeros64(mask);
      if ((mask_msb + mask_width + lsb) == 64) {
        Arm64OperandGenerator g(this);
        DCHECK_EQ(lsb, base::bits::CountTrailingZeros64(mask));
        Emit(kArm64Ubfx, g.DefineAsRegister(node),
             g.UseRegister(bitwise_and.left()),
             g.UseImmediateOrTemp(op.right(), lsb),
             g.TempImmediate(mask_width));
        return;
      }
    }
  }
  VisitRRO(this, kArm64Lsr, node, kShift64Imm);
}

void InstructionSelector::VisitWord32Sar(OpIndex node) {
  if (TryEmitBitfieldExtract32(this, node)) {
    return;
  }

  const ShiftOp& shift = Get(node).Cast<ShiftOp>();
  const Operation& lhs = Get(shift.left());
  uint64_t constant_right;
  const bool right_is_constant =
      MatchUnsignedIntegralConstant(shift.right(), &constant_right);
  if (lhs.Is<Opmask::kWord32SignedMulOverflownBits>() && right_is_constant &&
      CanCover(node, shift.left())) {
    // Combine this shift with the multiply and shift that would be generated
    // by Int32MulHigh.
    Arm64OperandGenerator g(this);
    const WordBinopOp& mul_overflow = lhs.Cast<WordBinopOp>();
    int shift_by = constant_right & 0x1F;
    InstructionOperand const smull_operand = g.TempRegister();
    Emit(kArm64Smull, smull_operand, g.UseRegister(mul_overflow.left()),
         g.UseRegister(mul_overflow.right()));
    Emit(kArm64Asr, g.DefineAsRegister(node), smull_operand,
         g.TempImmediate(32 + shift_by));
    return;
  }

  if (lhs.Is<Opmask::kWord32Add>() && right_is_constant &&
      CanCover(node, shift.left())) {
    const WordBinopOp& add = Get(shift.left()).Cast<WordBinopOp>();
    const Operation& lhs = Get(add.left());
    if (lhs.Is<Opmask::kWord32SignedMulOverflownBits>() &&
        CanCover(shift.left(), add.left())) {
      // Combine the shift that would be generated by Int32MulHigh with the add
      // on the left of this Sar operation. We do it here, as the result of the
      // add potentially has 33 bits, so we have to ensure the result is
      // truncated by being the input to this 32-bit Sar operation.
      Arm64OperandGenerator g(this);
      const WordBinopOp& mul = lhs.Cast<WordBinopOp>();

      InstructionOperand const smull_operand = g.TempRegister();
      Emit(kArm64Smull, smull_operand, g.UseRegister(mul.left()),
           g.UseRegister(mul.right()));

      InstructionOperand const add_operand = g.TempRegister();
      Emit(kArm64Add | AddressingModeField::encode(kMode_Operand2_R_ASR_I),
           add_operand, g.UseRegister(add.right()), smull_operand,
           g.TempImmediate(32));

      Emit(kArm64Asr32, g.DefineAsRegister(node), add_operand,
           g.UseImmediate(shift.right()));
      return;
    }
  }

  VisitRRO(this, kArm64Asr32, node, kShift32Imm);
}

void InstructionSelector::VisitWord64Sar(OpIndex node) {
  if (TryEmitExtendingLoad(this, node)) return;

  // Select Sbfx(x, imm, 32-imm) for Word64Sar(ChangeInt32ToInt64(x), imm)
  // where possible
  const ShiftOp& shiftop = Get(node).Cast<ShiftOp>();
  const Operation& lhs = Get(shiftop.left());

  int64_t constant_rhs;
  if (lhs.Is<Opmask::kChangeInt32ToInt64>() &&
      MatchIntegralWord64Constant(shiftop.right(), &constant_rhs) &&
      is_uint5(constant_rhs) && CanCover(node, shiftop.left())) {
    // Don't select Sbfx here if Asr(Ldrsw(x), imm) can be selected for
    // Word64Sar(ChangeInt32ToInt64(Load(x)), imm)
    OpIndex input = lhs.Cast<ChangeOp>().input();
    if (!Get(input).Is<LoadOp>() || !CanCover(shiftop.left(), input)) {
      Arm64OperandGenerator g(this);
      int right = static_cast<int>(constant_rhs);
      Emit(kArm64Sbfx, g.DefineAsRegister(node), g.UseRegister(input),
           g.UseImmediate(right), g.UseImmediate(32 - right));
      return;
    }
  }

  VisitRRO(this, kArm64Asr, node, kShift64Imm);
}

void InstructionSelector::VisitWord32Rol(OpIndex node) { UNREACHABLE(); }

void InstructionSelector::VisitWord64Rol(OpIndex node) { UNREACHABLE(); }

void InstructionSelector::VisitWord32Ror(OpIndex node) {
  VisitRRO(this, kArm64Ror32, node, kShift32Imm);
}

void InstructionSelector::VisitWord64Ror(OpIndex node) {
  VisitRRO(this, kArm64Ror, node, kShift64Imm);
}

#define RR_OP_T_LIST(V)                                       \
  V(Float32Sqrt, kArm64Float32Sqrt)                           \
  V(Float64Sqrt, kArm64Float64Sqrt)                           \
  V(Float32RoundDown, kArm64Float32RoundDown)                 \
  V(Float64RoundDown, kArm64Float64RoundDown)                 \
  V(Float32RoundUp, kArm64Float32RoundUp)                     \
  V(Float64RoundUp, kArm64Float64RoundUp)                     \
  V(Float32RoundTruncate, kArm64Float32RoundTruncate)         \
  V(Float64RoundTruncate, kArm64Float64RoundTruncate)         \
  V(Float64RoundTiesAway, kArm64Float64RoundTiesAway)         \
  V(Float32RoundTiesEven, kArm64Float32RoundTiesEven)         \
  V(Float64RoundTiesEven, kArm64Float64RoundTiesEven)         \
  V(Float64SilenceNaN, kArm64Float64SilenceNaN)               \
  V(ChangeInt32ToFloat64, kArm64Int32ToFloat64)               \
  V(RoundFloat64ToInt32, kArm64Float64ToInt32)                \
  V(ChangeFloat32ToFloat64, kArm64Float32ToFloat64)           \
  V(RoundInt32ToFloat32, kArm64Int32ToFloat32)                \
  V(RoundUint32ToFloat32, kArm64Uint32ToFloat32)              \
  V(ChangeInt64ToFloat64, kArm64Int64ToFloat64)               \
  V(ChangeUint32ToFloat64, kArm64Uint32ToFloat64)             \
  V(ChangeFloat64ToInt32, kArm64Float64ToInt32)               \
  V(ChangeFloat64ToInt64, kArm64Float64ToInt64)               \
  V(ChangeFloat64ToUint32, kArm64Float64ToUint32)             \
  V(RoundInt64ToFloat32, kArm64Int64ToFloat32)                \
  V(RoundInt64ToFloat64, kArm64Int64ToFloat64)                \
  V(RoundUint64ToFloat32, kArm64Uint64ToFloat32)              \
  V(RoundUint64ToFloat64, kArm64Uint64ToFloat64)              \
  V(BitcastFloat32ToInt32, kArm64Float64ExtractLowWord32)     \
  V(BitcastFloat64ToInt64, kArm64U64MoveFloat64)              \
  V(BitcastInt32ToFloat32, kArm64Float64MoveU64)              \
  V(BitcastInt64ToFloat64, kArm64Float64MoveU64)              \
  V(TruncateFloat64ToFloat32, kArm64Float64ToFloat32)         \
  V(TruncateFloat64ToWord32, kArchTruncateDoubleToI)          \
  V(TruncateFloat64ToUint32, kArm64Float64ToUint32)           \
  V(Float64ExtractLowWord32, kArm64Float64ExtractLowWord32)   \
  V(Float64ExtractHighWord32, kArm64Float64ExtractHighWord32) \
  V(Word64Clz, kArm64Clz)                                     \
  V(Word32Clz, kArm64Clz32)                                   \
  V(Word32Popcnt, kArm64Cnt32)                                \
  V(Word64Popcnt, kArm64Cnt64)                                \
  V(Word32ReverseBits, kArm64Rbit32)                          \
  V(Word64ReverseBits, kArm64Rbit)                            \
  V(Word32ReverseBytes, kArm64Rev32)                          \
  V(Word64ReverseBytes, kArm64Rev)                            \
  IF_SIMD128(V, F16x8Ceil, kArm64Float16RoundUp)              \
  IF_SIMD128(V, F16x8Floor, kArm64Float16RoundDown)           \
  IF_SIMD128(V, F16x8Trunc, kArm64Float16RoundTruncate)       \
  IF_SIMD128(V, F16x8NearestInt, kArm64Float16RoundTiesEven)  \
  IF_SIMD128(V, F32x4Ceil, kArm64Float32RoundUp)              \
  IF_SIMD128(V, F32x4Floor, kArm64Float32RoundDown)           \
  IF_SIMD128(V, F32x4Trunc, kArm64Float32RoundTruncate)       \
  IF_SIMD128(V, F32x4NearestInt, kArm64Float32RoundTiesEven)  \
  IF_SIMD128(V, F64x2Ceil, kArm64Float64RoundUp)              \
  IF_SIMD128(V, F64x2Floor, kArm64Float64RoundDown)           \
  IF_SIMD128(V, F64x2Trunc, kArm64Float64RoundTruncate)       \
  IF_SIMD128(V, F64x2NearestInt, kArm64Float64RoundTiesEven)

#define RRR_OP_T_LIST(V)          \
  V(Int32Div, kArm64Idiv32)       \
  V(Int64Div, kArm64Idiv)         \
  V(Uint32Div, kArm64Udiv32)      \
  V(Uint64Div, kArm64Udiv)        \
  V(Int32Mod, kArm64Imod32)       \
  V(Int64Mod, kArm64Imod)         \
  V(Uint32Mod, kArm64Umod32)      \
  V(Uint64Mod, kArm64Umod)        \
  V(Float32Add, kArm64Float32Add) \
  V(Float64Add, kArm64Float64Add) \
  V(Float32Sub, kArm64Float32Sub) \
  V(Float64Sub, kArm64Float64Sub) \
  V(Float32Div, kArm64Float32Div) \
  V(Float64Div, kArm64Float64Div) \
  V(Float32Max, kArm64Float32Max) \
  V(Float64Max, kArm64Float64Max) \
  V(Float32Min, kArm64Float32Min) \
  V(Float64Min, kArm64Float64Min) \
  IF_SIMD128(V, I8x16Swizzle, kArm64S128Tbl1)

#define RR_VISITOR(Name, opcode)                        \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitRR(this, opcode, node);                        \
  }
RR_OP_T_LIST(RR_VISITOR)
#undef RR_VISITOR
#undef RR_OP_T_LIST

#define RRR_VISITOR(Name, opcode)                       \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitRRR(this, opcode, node);                       \
  }
RRR_OP_T_LIST(RRR_VISITOR)
#undef RRR_VISITOR
#undef RRR_OP_T_LIST

void InstructionSelector::VisitWord32Ctz(OpIndex node) {
  DCHECK(CpuFeatures::IsSupported(CSSC));

  VisitRR(this, kArm64Ctz32, node);
}

void InstructionSelector::VisitWord64Ctz(OpIndex node) {
  DCHECK(CpuFeatures::IsSupported(CSSC));

  VisitRR(this, kArm64Ctz, node);
}

void InstructionSelector::VisitInt32Add(OpIndex node) {
  const WordBinopOp& add = this->Get(node).Cast<WordBinopOp>();
  DCHECK(add.Is<Opmask::kWord32Add>());
  V<Word32> left = add.left<Word32>();
  V<Word32> right = add.right<Word32>();
  // Select Madd(x, y, z) for Add(Mul(x, y), z) or Add(z, Mul(x, y)).
  if (TryEmitMultiplyAddInt32(this, node, left, right) ||
      TryEmitMultiplyAddInt32(this, node, right, left)) {
    return;
  }
  VisitAddSub(this, node, kArm64Add32, kArm64Sub32);
}

void InstructionSelector::VisitInt64Add(OpIndex node) {
  const WordBinopOp& add = this->Get(node).Cast<WordBinopOp>();
  DCHECK(add.Is<Opmask::kWord64Add>());
  V<Word64> left = add.left<Word64>();
  V<Word64> right = add.right<Word64>();
  // Select Madd(x, y, z) for Add(Mul(x, y), z) or Add(z, Mul(x, y)).
  if (TryEmitMultiplyAddInt64(this, node, left, right) ||
      TryEmitMultiplyAddInt64(this, node, right, left)) {
    return;
  }
  VisitAddSub(this, node, kArm64Add, kArm64Sub);
}

void InstructionSelector::VisitInt32Sub(OpIndex node) {
  DCHECK(this->Get(node).Is<Opmask::kWord32Sub>());

  // Select Msub(x, y, a) for Sub(a, Mul(x, y)).
  if (TryEmitMultiplySub<Opmask::kWord32Mul>(this, node, kArm64Msub32)) {
    return;
  }

  VisitAddSub(this, node, kArm64Sub32, kArm64Add32);
}

void InstructionSelector::VisitInt64Sub(OpIndex node) {
  DCHECK(this->Get(node).Is<Opmask::kWord64Sub>());

  // Select Msub(x, y, a) for Sub(a, Mul(x, y)).
  if (TryEmitMultiplySub<Opmask::kWord64Mul>(this, node, kArm64Msub)) {
    return;
  }

  VisitAddSub(this, node, kArm64Sub, kArm64Add);
}

namespace {

void EmitInt32MulWithOverflow(InstructionSelector* selector, OpIndex node,
                              FlagsContinuation* cont) {
  Arm64OperandGenerator g(selector);
  const OverflowCheckedBinopOp& mul =
      selector->Get(node).Cast<OverflowCheckedBinopOp>();
  InstructionOperand result = g.DefineAsRegister(node);
  InstructionOperand left = g.UseRegister(mul.left());

  int32_t constant_rhs;
  if (selector->MatchIntegralWord32Constant(mul.right(), &constant_rhs) &&
      base::bits::IsPowerOfTwo(constant_rhs)) {
    // Sign extend the bottom 32 bits and shift left.
    int32_t shift = base::bits::WhichPowerOfTwo(constant_rhs);
    selector->Emit(kArm64Sbfiz, result, left, g.TempImmediate(shift),
                   g.TempImmediate(32));
  } else {
    InstructionOperand right = g.UseRegister(mul.right());
    selector->Emit(kArm64Smull, result, left, right);
  }

  InstructionCode opcode =
      kArm64Cmp | AddressingModeField::encode(kMode_Operand2_R_SXTW);
  selector->EmitWithContinuation(opcode, result, result, cont);
}

void EmitInt64MulWithOverflow(InstructionSelector* selector, OpIndex node,
                              FlagsContinuation* cont) {
  Arm64OperandGenerator g(selector);
  const OverflowCheckedBinopOp& op =
      selector->Cast<OverflowCheckedBinopOp>(node);
  InstructionOperand result = g.DefineAsRegister(node);
  InstructionOperand left = g.UseRegister(op.left());
  InstructionOperand high = g.TempRegister();

  InstructionOperand right = g.UseRegister(op.right());
  selector->Emit(kArm64Mul, result, left, right);
  selector->Emit(kArm64Smulh, high, left, right);

  // Test whether {high} is a sign-extension of {result}.
  InstructionCode opcode =
      kArm64Cmp | AddressingModeField::encode(kMode_Operand2_R_ASR_I);
  selector->EmitWithContinuation(opcode, high, result, g.TempImmediate(63),
                                 cont);
}

}  // namespace

void InstructionSelector::VisitInt32Mul(OpIndex node) {
  Arm64OperandGenerator g(this);
  const WordBinopOp& mul = Get(node).Cast<WordBinopOp>();
  DCHECK(mul.Is<Opmask::kWord32Mul>());

  // First, try to reduce the multiplication to addition with left shift.
  // x * (2^k + 1) -> x + (x << k)
  int32_t shift = LeftShiftForReducedMultiply(this, mul.right());
  if (shift > 0) {
    Emit(kArm64Add32 | AddressingModeField::encode(kMode_Operand2_R_LSL_I),
         g.DefineAsRegister(node), g.UseRegister(mul.left()),
         g.UseRegister(mul.left()), g.TempImmediate(shift));
    return;
  }

  // Select Mneg(x, y) for Mul(Sub(0, x), y) or Mul(y, Sub(0, x)).
  if (TryEmitMultiplyNegateInt32(this, node, mul.left(), mul.right()) ||
      TryEmitMultiplyNegateInt32(this, node, mul.right(), mul.left())) {
    return;
  }

  VisitRRR(this, kArm64Mul32, node);
}

void InstructionSelector::VisitInt64Mul(OpIndex node) {
  Arm64OperandGenerator g(this);
  const WordBinopOp& mul = Get(node).Cast<WordBinopOp>();
  DCHECK(mul.Is<Opmask::kWord64Mul>());

  // First, try to reduce the multiplication to addition with left shift.
  // x * (2^k + 1) -> x + (x << k)
  int32_t shift = LeftShiftForReducedMultiply(this, mul.right());
  if (shift > 0) {
    Emit(kArm64Add | AddressingModeField::encode(kMode_Operand2_R_LSL_I),
         g.DefineAsRegister(node), g.UseRegister(mul.left()),
         g.UseRegister(mul.left()), g.TempImmediate(shift));
    return;
  }

  // Select Mneg(x, y) for Mul(Sub(0, x), y) or Mul(y, Sub(0, x)).
  if (TryEmitMultiplyNegateInt64(this, node, mul.left(), mul.right()) ||
      TryEmitMultiplyNegateInt64(this, node, mul.right(), mul.left())) {
    return;
  }

  VisitRRR(this, kArm64Mul, node);
}

void InstructionSelector::VisitWord64MulWide(OpIndex node, bool is_signed) {
  Arm64OperandGenerator g(this);

  // Arm64 doesn't have a dedicated single instruction to return the 128-bit
  // product of two 64 bit operands but we can use two multiply instructions
  // (Mul and either Smulh or Umulh).
  const turboshaft::Word64MulWideOp& op =
      this->Get(node).Cast<turboshaft::Word64MulWideOp>();

  InstructionOperand left = g.UseRegister(op.left());
  InstructionOperand right = g.UseRegister(op.right());

  OptionalOpIndex out_low = FindProjection(node, 0);
  Emit(kArm64Mul, g.DefineAsRegister(out_low.valid() ? out_low.value() : node),
       left, right);

  OptionalOpIndex out_high = FindProjection(node, 1);
  if (out_high.valid() && IsUsed(out_high.value())) {
    InstructionCode high_opcode = is_signed ? kArm64Smulh : kArm64Umulh;
    Emit(high_opcode, g.DefineAsRegister(out_high.value()), left, right);
  }
}
namespace {

void VisitWideAddSub(InstructionSelector* selector, OpIndex node, bool is_add) {
  Arm64OperandGenerator g(selector);
  const auto& op = selector->Get(node).Cast<Word64AddSub128BinopOp>();

  OptionalV<Word64> out_low = selector->FindProjection(node, 0);
  OptionalV<Word64> out_high = selector->FindProjection(node, 1);

  InstructionCode opcode = is_add ? kArm64Add128 : kArm64Sub128;
  InstructionCode opcode_no_high = is_add ? kArm64Add : kArm64Sub;

  if (!out_high.valid() || !selector->IsUsed(out_high.value())) {
    if (out_low.valid() && selector->IsUsed(out_low.value())) {
      InstructionOperand b_low_op =
          g.UseOperand(op.right_low(), kArithmeticImm);
      selector->Emit(opcode_no_high, g.DefineAsRegister(out_low.value()),
                     g.UseRegister(op.left_low()), b_low_op);
    }
    return;
  }

  InstructionOperand inputs[4];
  size_t input_count = 0;
  InstructionOperand outputs[2];
  size_t output_count = 0;

  inputs[input_count++] = g.UseRegister(op.left_low());
  inputs[input_count++] = g.UseOperand(op.right_low(), kArithmeticImm);

  inputs[input_count++] = g.UseUniqueRegister(op.left_high());
  inputs[input_count++] = g.UseUniqueRegister(op.right_high());

  outputs[output_count++] =
      g.DefineAsRegister(out_low.valid() ? out_low.value() : node);
  outputs[output_count++] = g.DefineAsRegister(out_high.value());

  selector->Emit(opcode, output_count, outputs, input_count, inputs);
}

}  // namespace

void InstructionSelector::VisitUint64Add128(OpIndex node) {
  VisitWideAddSub(this, node, true);
}

void InstructionSelector::VisitUint64Sub128(OpIndex node) {
  VisitWideAddSub(this, node, false);
}

void InstructionSelector::VisitUint64Add3WithCarry(OpIndex node) {
  Arm64OperandGenerator g(this);
  InstructionOperand inputs[3];
  size_t input_count = 0;
  InstructionOperand outputs[2];
  size_t output_count = 0;
  const auto& op = this->Get(node).Cast<Word64Add3Op>();

  inputs[input_count++] = g.UseRegister(op.first());
  inputs[input_count++] = g.UseOperand(op.second(), kArithmeticImm);
  inputs[input_count++] = g.UseUniqueOperand(op.third(), kArithmeticImm);

  OptionalOpIndex out_low = FindProjection(node, 0);
  outputs[output_count++] =
      g.DefineAsRegister(out_low.valid() ? out_low.value() : node);

  OptionalOpIndex out_high = FindProjection(node, 1);
  if (out_high.valid() && IsUsed(out_high.value())) {
    outputs[output_count++] = g.DefineAsRegister(out_high.value());
  }

  Emit(kArm64Add64_3, output_count, outputs, input_count, inputs);
}

#if V8_ENABLE_SIMD128

namespace {
void VisitExtMul(InstructionSelector* selector, ArchOpcode opcode, OpIndex node,
                 LaneSize dst_lane_size) {
  InstructionCode code = opcode;
  code |= LaneSizeField::encode(dst_lane_size);
  VisitRRR(selector, code, node);
}
}  // namespace

void InstructionSelector::VisitI16x8ExtMulLowI8x16S(OpIndex node) {
  VisitExtMul(this, kArm64Smull, node, LaneSize::kL16);
}

void InstructionSelector::VisitI16x8ExtMulHighI8x16S(OpIndex node) {
  VisitExtMul(this, kArm64Smull2, node, LaneSize::kL16);
}

void InstructionSelector::VisitI16x8ExtMulLowI8x16U(OpIndex node) {
  VisitExtMul(this, kArm64Umull, node, LaneSize::kL16);
}

void InstructionSelector::VisitI16x8ExtMulHighI8x16U(OpIndex node) {
  VisitExtMul(this, kArm64Umull2, node, LaneSize::kL16);
}

void InstructionSelector::VisitI32x4ExtMulLowI16x8S(OpIndex node) {
  VisitExtMul(this, kArm64Smull, node, LaneSize::kL32);
}

void InstructionSelector::VisitI32x4ExtMulHighI16x8S(OpIndex node) {
  VisitExtMul(this, kArm64Smull2, node, LaneSize::kL32);
}

void InstructionSelector::VisitI32x4ExtMulLowI16x8U(OpIndex node) {
  VisitExtMul(this, kArm64Umull, node, LaneSize::kL32);
}

void InstructionSelector::VisitI32x4ExtMulHighI16x8U(OpIndex node) {
  VisitExtMul(this, kArm64Umull2, node, LaneSize::kL32);
}

void InstructionSelector::VisitI64x2ExtMulLowI32x4S(OpIndex node) {
  VisitExtMul(this, kArm64Smull, node, LaneSize::kL64);
}

void InstructionSelector::VisitI64x2ExtMulHighI32x4S(OpIndex node) {
  VisitExtMul(this, kArm64Smull2, node, LaneSize::kL64);
}

void InstructionSelector::VisitI64x2ExtMulLowI32x4U(OpIndex node) {
  VisitExtMul(this, kArm64Umull, node, LaneSize::kL64);
}

void InstructionSelector::VisitI64x2ExtMulHighI32x4U(OpIndex node) {
  VisitExtMul(this, kArm64Umull2, node, LaneSize::kL64);
}

namespace {
void VisitExtAddPairwise(InstructionSelector* selector, ArchOpcode opcode,
                         OpIndex node, LaneSize dst_lane_size) {
  InstructionCode code = opcode;
  code |= LaneSizeField::encode(dst_lane_size);
  VisitRR(selector, code, node);
}
}  // namespace

void InstructionSelector::VisitI32x4ExtAddPairwiseI16x8S(OpIndex node) {
  VisitExtAddPairwise(this, kArm64Saddlp, node, LaneSize::kL32);
}

void InstructionSelector::VisitI32x4ExtAddPairwiseI16x8U(OpIndex node) {
  VisitExtAddPairwise(this, kArm64Uaddlp, node, LaneSize::kL32);
}

void InstructionSelector::VisitI16x8ExtAddPairwiseI8x16S(OpIndex node) {
  VisitExtAddPairwise(this, kArm64Saddlp, node, LaneSize::kL16);
}

void InstructionSelector::VisitI16x8ExtAddPairwiseI8x16U(OpIndex node) {
  VisitExtAddPairwise(this, kArm64Uaddlp, node, LaneSize::kL16);
}
#endif  // V8_ENABLE_SIMD128

void InstructionSelector::VisitInt32MulHigh(OpIndex node) {
  Arm64OperandGenerator g(this);
  const WordBinopOp& op = Cast<WordBinopOp>(node);
  InstructionOperand const smull_operand = g.TempRegister();
  Emit(kArm64Smull, smull_operand, g.UseRegister(op.left()),
       g.UseRegister(op.right()));
  Emit(kArm64Lsr, g.DefineAsRegister(node), smull_operand, g.TempImmediate(32));
}

void InstructionSelector::VisitInt64MulHigh(OpIndex node) {
  return VisitRRR(this, kArm64Smulh, node);
}

void InstructionSelector::VisitUint32MulHigh(OpIndex node) {
  Arm64OperandGenerator g(this);
  const WordBinopOp& op = Cast<WordBinopOp>(node);
  InstructionOperand const smull_operand = g.TempRegister();
  Emit(kArm64Umull, smull_operand, g.UseRegister(op.left()),
       g.UseRegister(op.right()));
  Emit(kArm64Lsr, g.DefineAsRegister(node), smull_operand, g.TempImmediate(32));
}

void InstructionSelector::VisitUint64MulHigh(OpIndex node) {
  return VisitRRR(this, kArm64Umulh, node);
}

void InstructionSelector::VisitTruncateFloat32ToInt32(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ChangeOp& op = Cast<ChangeOp>(node);
  InstructionCode opcode = kArm64Float32ToInt32;
  opcode |=
      MiscField::encode(op.Is<Opmask::kTruncateFloat32ToInt32OverflowToMin>());
  Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input()));
}

void InstructionSelector::VisitTruncateFloat32ToUint32(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ChangeOp& op = Cast<ChangeOp>(node);
  InstructionCode opcode = kArm64Float32ToUint32;
  if (op.Is<Opmask::kTruncateFloat32ToUint32OverflowToMin>()) {
    opcode |= MiscField::encode(true);
  }

  Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input()));
}

void InstructionSelector::VisitTryTruncateFloat32ToInt64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const TryChangeOp& op = Cast<TryChangeOp>(node);

  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[2];
  size_t output_count = 0;
  outputs[output_count++] = g.DefineAsRegister(node);

  OptionalOpIndex success_output = FindProjection(node, 1);
  if (success_output.valid()) {
    outputs[output_count++] = g.DefineAsRegister(success_output.value());
  }

  Emit(kArm64Float32ToInt64, output_count, outputs, 1, inputs);
}

void InstructionSelector::VisitTruncateFloat64ToInt64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ChangeOp& op = Cast<ChangeOp>(node);
  InstructionCode opcode = kArm64Float64ToInt64;
  if (op.Is<Opmask::kTruncateFloat64ToInt64OverflowToMin>()) {
    opcode |= MiscField::encode(true);
  }

  Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input()));
}

void InstructionSelector::VisitTryTruncateFloat64ToInt64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const TryChangeOp& op = Cast<TryChangeOp>(node);

  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[2];
  size_t output_count = 0;
  outputs[output_count++] = g.DefineAsRegister(node);

  OptionalOpIndex success_output = FindProjection(node, 1);
  if (success_output.valid()) {
    outputs[output_count++] = g.DefineAsRegister(success_output.value());
  }

  Emit(kArm64Float64ToInt64, output_count, outputs, 1, inputs);
}

void InstructionSelector::VisitTruncateFloat64ToFloat16RawBits(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ChangeOp& op = Cast<ChangeOp>(node);
  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[] = {g.DefineAsRegister(node)};
  InstructionOperand temps[] = {g.TempDoubleRegister()};
  Emit(kArm64Float64ToFloat16RawBits, arraysize(outputs), outputs,
       arraysize(inputs), inputs, arraysize(temps), temps);
}

void InstructionSelector::VisitChangeFloat16RawBitsToFloat64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ChangeOp& op = Cast<ChangeOp>(node);
  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[] = {g.DefineAsRegister(node)};
  InstructionOperand temps[] = {g.TempDoubleRegister()};
  Emit(kArm64Float16RawBitsToFloat64, arraysize(outputs), outputs,
       arraysize(inputs), inputs, arraysize(temps), temps);
}

void InstructionSelector::VisitTryTruncateFloat32ToUint64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const TryChangeOp& op = Cast<TryChangeOp>(node);

  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[2];
  size_t output_count = 0;
  outputs[output_count++] = g.DefineAsRegister(node);

  OptionalOpIndex success_output = FindProjection(node, 1);
  if (success_output.valid()) {
    outputs[output_count++] = g.DefineAsRegister(success_output.value());
  }

  Emit(kArm64Float32ToUint64, output_count, outputs, 1, inputs);
}

void InstructionSelector::VisitTryTruncateFloat64ToUint64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const TryChangeOp& op = Cast<TryChangeOp>(node);

  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[2];
  size_t output_count = 0;
  outputs[output_count++] = g.DefineAsRegister(node);

  OptionalOpIndex success_output = FindProjection(node, 1);
  if (success_output.valid()) {
    outputs[output_count++] = g.DefineAsRegister(success_output.value());
  }

  Emit(kArm64Float64ToUint64, output_count, outputs, 1, inputs);
}

void InstructionSelector::VisitChangeFloat64ToUint64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const ChangeOp& op = Cast<ChangeOp>(node);
  InstructionCode opcode = kArm64Float64ToUint64;
  if (op.Is<Opmask::kTruncateFloat64ToUint64OverflowToMin>()) {
    opcode |= MiscField::encode(true);
  }

  Emit(opcode, g.DefineAsRegister(node), g.UseRegister(op.input()));
}

void InstructionSelector::VisitTryTruncateFloat64ToInt32(OpIndex node) {
  Arm64OperandGenerator g(this);
  const TryChangeOp& op = Cast<TryChangeOp>(node);
  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[2];
  size_t output_count = 0;
  outputs[output_count++] = g.DefineAsRegister(node);

  OptionalOpIndex success_output = FindProjection(node, 1);
  if (success_output.valid()) {
    outputs[output_count++] = g.DefineAsRegister(success_output.value());
  }

  Emit(kArm64Float64ToInt32, output_count, outputs, 1, inputs);
}

void InstructionSelector::VisitTryTruncateFloat64ToUint32(OpIndex node) {
  Arm64OperandGenerator g(this);
  const TryChangeOp& op = Cast<TryChangeOp>(node);
  InstructionOperand inputs[] = {g.UseRegister(op.input())};
  InstructionOperand outputs[2];
  size_t output_count = 0;
  outputs[output_count++] = g.DefineAsRegister(node);

  OptionalOpIndex success_output = FindProjection(node, 1);
  if (success_output.valid()) {
    outputs[output_count++] = g.DefineAsRegister(success_output.value());
  }

  Emit(kArm64Float64ToUint32, output_count, outputs, 1, inputs);
}

void InstructionSelector::VisitChangeInt32ToInt64(OpIndex node) {
  const ChangeOp& change_op = this->Get(node).template Cast<ChangeOp>();
  const Operation& input_op = this->Get(change_op.input());
  if (input_op.Is<LoadOp>() && CanCover(node, change_op.input())) {
    auto load = load_view(change_op.input());
    // Generate sign-extending load.
    MemoryRepresentation loaded_rep = load.ts_loaded_rep();
    MachineRepresentation rep = load.loaded_rep().representation();
    InstructionCode opcode = kArchNop;
    ImmediateMode immediate_mode = kNoImmediate;
    switch (rep) {
      case MachineRepresentation::kBit:  // Fall through.
      case MachineRepresentation::kWord8:
        opcode = loaded_rep.IsSigned() ? kArm64Ldrsb : kArm64Ldrb;
        immediate_mode = kLoadStoreImm8;
        break;
      case MachineRepresentation::kWord16:
        opcode = loaded_rep.IsSigned() ? kArm64Ldrsh : kArm64Ldrh;
        immediate_mode = kLoadStoreImm16;
        break;
      case MachineRepresentation::kWord32:
      case MachineRepresentation::kWord64:
        // Since BitcastElider may remove nodes of
        // IrOpcode::kTruncateInt64ToInt32 and directly use the inputs, values
        // with kWord64 can also reach this line.
      case MachineRepresentation::kTaggedSigned:
      case MachineRepresentation::kTagged:
      case MachineRepresentation::kTaggedPointer:
        opcode = kArm64Ldrsw;
        immediate_mode = kLoadStoreImm32;
        break;
      default:
        UNREACHABLE();
    }
    Arm64OperandGenerator g(this);
    EmitLoad(this, change_op.input(), opcode, g.DefineAsRegister(node),
             immediate_mode, loaded_rep);
    return;
  }
  if ((input_op.Is<Opmask::kWord32ShiftRightArithmetic>() ||
       input_op.Is<Opmask::kWord32ShiftRightArithmeticShiftOutZeros>()) &&
      CanCover(node, change_op.input())) {
    const ShiftOp& sar = input_op.Cast<ShiftOp>();
    if (int64_t constant; MatchSignedIntegralConstant(sar.right(), &constant)) {
      Arm64OperandGenerator g(this);
      // Mask the shift amount, to keep the same semantics as Word32Sar.
      int right = constant & 0x1F;
      Emit(kArm64Sbfx, g.DefineAsRegister(node), g.UseRegister(sar.left()),
           g.TempImmediate(right), g.TempImmediate(32 - right));
      return;
    }
  }
  VisitRR(this, kArm64Sxtw, node);
}

bool InstructionSelector::ZeroExtendsWord32ToWord64NoPhis(OpIndex node) {
  DCHECK(!this->Get(node).Is<PhiOp>());
  const Operation& op = this->Get(node);
  // 32-bit operations will write their result in a W register (implicitly
  // clearing the top 32-bit of the corresponding X register) so the
  // zero-extension is a no-op.
  switch (op.opcode) {
    case Opcode::kWordBinop:
      return op.Cast<WordBinopOp>().rep == WordRepresentation::Word32();
    case Opcode::kShift: {
      const ShiftOp& shift = op.Cast<ShiftOp>();
      if (shift.rep != WordRepresentation::Word32()) return false;
      if ((shift.kind == ShiftOp::Kind::kShiftRightArithmetic ||
           shift.kind == ShiftOp::Kind::kShiftRightArithmeticShiftOutZeros) &&
          Get(shift.left()).Is<Opmask::kWord32SignedMulOverflownBits>()) {
        // VisitWord32Sar combines Word32Sar(Int32MulHigh, const) into a 64-bit
        // Smull + Asr, which leaves sign bits in the upper 32 bits.
        return false;
      }
      return true;
    }
    case Opcode::kComparison:
      return op.Cast<ComparisonOp>().rep == RegisterRepresentation::Word32();
    case Opcode::kOverflowCheckedBinop: {
      const OverflowCheckedBinopOp& binop = op.Cast<OverflowCheckedBinopOp>();
      if (binop.rep != WordRepresentation::Word32()) return false;
      switch (binop.kind) {
        case OverflowCheckedBinopOp::Kind::kSignedAdd:
        case OverflowCheckedBinopOp::Kind::kSignedSub:
          return true;
        case OverflowCheckedBinopOp::Kind::kSignedMul:
          // EmitInt32MulWithOverflow doesn't zero-extend because Arm64 doesn't
          // have a flag-setting int32 multiplication.
          return false;
      }
    }
    case Opcode::kProjection:
      return ZeroExtendsWord32ToWord64NoPhis(op.Cast<ProjectionOp>().input());
    case Opcode::kSelect: {
      // Csel, and a min or max replacing it, write a W register.
      return op.Cast<SelectOp>().rep == RegisterRepresentation::Word32();
    }
    case Opcode::kLoad: {
      RegisterRepresentation rep =
          op.Cast<LoadOp>().loaded_rep.ToRegisterRepresentation();
      return rep == RegisterRepresentation::Word32();
    }
    case Opcode::kChange: {
      const ChangeOp& change = op.Cast<ChangeOp>();
      // Fmov w0,s0 will clear the high 32bit of x0
      if (change.Is<Opmask::kChangeFloat32ToUint32>()) {
        return true;
      }
      return false;
    }
    default:
      return false;
  }
}

void InstructionSelector::VisitChangeUint32ToUint64(OpIndex node) {
  Arm64OperandGenerator g(this);
  OpIndex value = Cast<ChangeOp>(node).input();
  if (ZeroExtendsWord32ToWord64(value)) {
    return EmitIdentity(node);
  }
  Emit(kArm64Mov32, g.DefineAsRegister(node), g.UseRegister(value));
}

void InstructionSelector::VisitTruncateInt64ToInt32(OpIndex node) {
  Arm64OperandGenerator g(this);
  // The top 32 bits in the 64-bit register will be undefined, and
  // must not be used by a dependent node.
  EmitIdentity(node);
}

void InstructionSelector::VisitFloat64Mod(OpIndex node) {
  Arm64OperandGenerator g(this);
  const FloatBinopOp& op = Cast<FloatBinopOp>(node);
  Emit(kArm64Float64Mod, g.DefineAsFixed(node, d0), g.UseFixed(op.left(), d0),
       g.UseFixed(op.right(), d1))
      ->MarkAsCall();
}

void InstructionSelector::VisitFloat64Ieee754Binop(OpIndex node,
                                                   InstructionCode opcode) {
  Arm64OperandGenerator g(this);
  const FloatBinopOp& op = Cast<FloatBinopOp>(node);
  Emit(opcode, g.DefineAsFixed(node, d0), g.UseFixed(op.left(), d0),
       g.UseFixed(op.right(), d1))
      ->MarkAsCall();
}

void InstructionSelector::VisitFloat64Ieee754Unop(OpIndex node,
                                                  InstructionCode opcode) {
  Arm64OperandGenerator g(this);
  const FloatUnaryOp& op = Cast<FloatUnaryOp>(node);
  Emit(opcode, g.DefineAsFixed(node, d0), g.UseFixed(op.input(), d0))
      ->MarkAsCall();
}

void InstructionSelector::EmitMoveParamToFPR(OpIndex node, int index) {}

void InstructionSelector::EmitDecompressTaggedValue(OpIndex node,
                                                    InstructionOperand src_op) {
  Arm64OperandGenerator g(this);
  InstructionOperand result_op = g.DefineAsRegister(node);
  MachineRepresentation rep =
      sequence()->GetRepresentation(GetVirtualRegister(node));
  DCHECK(IsAnyTagged(rep) || IsAnyCompressed(rep));
  InstructionCode opcode =
      IsAnyCompressed(rep) ? kArm64Mov32 : kArm64LdrDecompressTagged;
  Emit(opcode, 1, &result_op, 1, &src_op);
}

void InstructionSelector::EmitMoveFPRToParam(InstructionOperand* op,
                                             LinkageLocation location) {}

void InstructionSelector::EmitPrepareArguments(
    ZoneVector<PushParameter>* arguments, const CallDescriptor* call_descriptor,
    OpIndex node) {
  Arm64OperandGenerator g(this);

  // `arguments` includes alignment "holes". This means that slots bigger than
  // kSystemPointerSize, e.g. Simd128, will span across multiple arguments.
  int slot_count = static_cast<int>(arguments->size());
  if (slot_count == 0) return;
  bool needs_padding = slot_count % 2 != 0;
  int claim_count = RoundUp(slot_count, 2);

  // The store to the lowest slot claims the stack space with a pre-indexed
  // address, `stp x1, x0, [sp, #-16]!`, when the claim fits the addressing
  // mode and the lowest slot is not a hole. Otherwise bump the stack pointer
  // separately.
  bool claim_with_store =
      (*arguments)[0].node.valid() &&
      internal::Assembler::IsImmLSUnscaled(-claim_count * kSystemPointerSize);
  if (!claim_with_store) {
    // TODO(titzer): claim and poke probably take small immediates.
    Emit(kArm64Claim, g.NoOutput(), g.TempImmediate(claim_count));
  }

  // Zero-valued constants (e.g. Smi zero) can be stored through the zero
  // register, but only for non-FP parameters: the code generator dispatches
  // FP pokes on the operand being an FP register.
  auto poke_value = [&](const PushParameter& input) {
    if (IsFloatingPoint(input.location.GetType().representation())) {
      return g.UseRegister(input.node);
    }
    return g.UseRegisterOrImmediateZero(input.node);
  };

  // Poke the arguments into the stack, lowest slot first so that the claiming
  // store comes before the others.
  int slot = 0;
  while (slot < slot_count) {
    PushParameter input0 = (*arguments)[slot];
    // Skip holes in the param array. These represent both extra slots for
    // multi-slot values and padding slots for alignment.
    if (!input0.node.valid()) {
      slot++;
      continue;
    }
    PushParameter input1 =
        slot + 1 < slot_count ? (*arguments)[slot + 1] : PushParameter();
    // Emit a poke-pair if consecutive parameters have the same type. The
    // parameter in the higher slot comes first, as for kArm64PokePair.
    // TODO(arm): Support consecutive Simd128 parameters.
    if (input1.node.valid() &&
        input0.location.GetType() == input1.location.GetType()) {
      if (slot == 0 && claim_with_store) {
        Emit(kArm64ClaimPokePair, g.NoOutput(), poke_value(input1),
             poke_value(input0), g.TempImmediate(claim_count));
      } else {
        Emit(kArm64PokePair, g.NoOutput(), poke_value(input1),
             poke_value(input0), g.TempImmediate(slot + 1));
      }
      slot += 2;
    } else if (needs_padding && slot == slot_count - 1 &&
               !IsFloatingPoint(input0.location.GetType().representation())) {
      // Store the padding slot together with the last parameter.
      if (slot == 0 && claim_with_store) {
        Emit(kArm64ClaimPokePair, g.NoOutput(), g.UseImmediate(0),
             poke_value(input0), g.TempImmediate(claim_count));
      } else {
        Emit(kArm64PokePair, g.NoOutput(), g.UseImmediate(0),
             poke_value(input0), g.TempImmediate(slot + 1));
      }
      needs_padding = false;
      slot += 2;
    } else {
      if (slot == 0 && claim_with_store) {
        Emit(kArm64ClaimPoke, g.NoOutput(), poke_value(input0),
             g.TempImmediate(claim_count));
      } else {
        Emit(kArm64Poke, g.NoOutput(), poke_value(input0),
             g.TempImmediate(slot));
      }
      slot++;
    }
  }

  if (needs_padding) {
    Emit(kArm64Poke, g.NoOutput(), g.UseImmediate(0),
         g.TempImmediate(claim_count - 1));
  }
}

void InstructionSelector::EmitPrepareResults(
    ZoneVector<PushParameter>* results, const CallDescriptor* call_descriptor,
    OpIndex node) {
  Arm64OperandGenerator g(this);

  for (PushParameter output : *results) {
    if (!output.location.IsCallerFrameSlot()) continue;
    // Skip any alignment holes in nodes.
    if (output.node.valid()) {
      DCHECK(!call_descriptor->IsCFunctionCall());

      if (output.location.GetType() == MachineType::Float32()) {
        MarkAsFloat32(output.node);
      } else if (output.location.GetType() == MachineType::Float64()) {
        MarkAsFloat64(output.node);
      } else if (output.location.GetType() == MachineType::Simd128()) {
        MarkAsSimd128(output.node);
      }

      int offset = call_descriptor->GetOffsetToReturns();
      int reverse_slot = -output.location.GetLocation() - offset;
#if V8_ENABLE_WEBASSEMBLY && V8_ENABLE_SANDBOX
      if (call_descriptor->IsAnyWasmFunctionCall() &&
          output.location.GetType() == MachineType::AnyTagged() &&
          IsReallyUsed(output.node)) {
        InstructionOperand temp = g.TempRegister();
        MarkAsRepresentation(MachineRepresentation::kTagged, temp);
        Emit(kArm64Peek, temp, g.UseImmediate(reverse_slot));
        EmitDecompressTaggedValue(output.node, temp);
        continue;
      }
#endif  // V8_ENABLE_WEBASSEMBLY && V8_ENABLE_SANDBOX
      Emit(kArm64Peek, g.DefineAsRegister(output.node),
           g.UseImmediate(reverse_slot));
    }
  }
}

bool InstructionSelector::IsTailCallAddressImmediate() { return false; }

namespace {

// Shared routine for multiple compare operations.
void VisitCompare(InstructionSelector* selector, InstructionCode opcode,
                  InstructionOperand left, InstructionOperand right,
                  FlagsContinuation* cont) {
  if (cont->IsSelect()) {
    Arm64OperandGenerator g(selector);
    InstructionOperand inputs[] = {
        left, right, g.UseRegisterOrImmediateZero(cont->true_value()),
        g.UseRegisterOrImmediateZero(cont->false_value())};
    selector->EmitWithContinuation(opcode, 0, nullptr, 4, inputs, cont);
  } else {
    selector->EmitWithContinuation(opcode, left, right, cont);
  }
}

// This function checks whether we can convert:
// ((a <op> b) cmp 0), b.<cond>
// to:
// (a <ops> b), b.<cond'>
// where <ops> is the flag setting version of <op>.
// We only generate conditions <cond'> that are a combination of the N
// and Z flags. This avoids the need to make this function dependent on
// the flag-setting operation.
bool CanUseFlagSettingBinop(FlagsCondition cond) {
  switch (cond) {
    case kEqual:
    case kNotEqual:
    case kSignedLessThan:
    case kSignedGreaterThanOrEqual:
    case kUnsignedLessThanOrEqual:  // x <= 0 -> x == 0
    case kUnsignedGreaterThan:      // x > 0 -> x != 0
      return true;
    default:
      return false;
  }
}

// Map <cond> to <cond'> so that the following transformation is possible:
// ((a <op> b) cmp 0), b.<cond>
// to:
// (a <ops> b), b.<cond'>
// where <ops> is the flag setting version of <op>.
FlagsCondition MapForFlagSettingBinop(FlagsCondition cond) {
  DCHECK(CanUseFlagSettingBinop(cond));
  switch (cond) {
    case kEqual:
    case kNotEqual:
      return cond;
    case kSignedLessThan:
      return kNegative;
    case kSignedGreaterThanOrEqual:
      return kPositiveOrZero;
    case kUnsignedLessThanOrEqual:  // x <= 0 -> x == 0
      return kEqual;
    case kUnsignedGreaterThan:  // x > 0 -> x != 0
      return kNotEqual;
    default:
      UNREACHABLE();
  }
}

// This function checks if we can perform the transformation:
// ((a <op> b) cmp 0), b.<cond>
// to:
// (a <ops> b), b.<cond'>
// where <ops> is the flag setting version of <op>, and if so,
// updates {node}, {opcode} and {cont} accordingly.
void MaybeReplaceCmpZeroWithFlagSettingBinop(InstructionSelector* selector,
                                             OpIndex* node, OpIndex binop,
                                             ArchOpcode* opcode,
                                             FlagsCondition cond,
                                             FlagsContinuation* cont,
                                             ImmediateMode* immediate_mode) {
  ArchOpcode binop_opcode;
  ArchOpcode no_output_opcode;
  ImmediateMode binop_immediate_mode;
  const Operation& op = selector->Get(binop);
  if (op.Is<Opmask::kWord32Add>()) {
    binop_opcode = kArm64Add32;
    no_output_opcode = kArm64Cmn32;
    binop_immediate_mode = kArithmeticImm;
  } else if (op.Is<Opmask::kWord32BitwiseAnd>()) {
    binop_opcode = kArm64And32;
    no_output_opcode = kArm64Tst32;
    binop_immediate_mode = kLogical32Imm;
  } else {
    UNREACHABLE();
  }
  if (selector->CanCover(*node, binop)) {
    // The comparison is the only user of the add or and, so we can generate
    // a cmn or tst instead.
    cont->Overwrite(MapForFlagSettingBinop(cond));
    *opcode = no_output_opcode;
    *node = binop;
    *immediate_mode = binop_immediate_mode;
  } else if ((cont->IsBranch() || cont->IsSet()) &&
             selector->IsOnlyUserOfNodeInSameBlock(*node, binop)) {
    // We can also handle the case where the add and the compare are in the
    // same basic block, and the compare is the only use of add in this basic
    // block (the add has users in other basic blocks). We only do this for
    // branches and sets as they can't end up breaking the schedule by pulling
    // the flag-setting instruction past its users.
    cont->Overwrite(MapForFlagSettingBinop(cond));
    *opcode = binop_opcode;
    *node = binop;
    *immediate_mode = binop_immediate_mode;
  }
}

// Map {cond} to kEqual or kNotEqual, so that we can select
// either TBZ or TBNZ when generating code for:
// (x cmp 0), b.{cond}
FlagsCondition MapForTbz(FlagsCondition cond) {
  switch (cond) {
    case kSignedLessThan:  // generate TBNZ
      return kNotEqual;
    case kSignedGreaterThanOrEqual:  // generate TBZ
      return kEqual;
    default:
      UNREACHABLE();
  }
}

// Map {cond} to kEqual or kNotEqual, so that we can select
// either CBZ or CBNZ when generating code for:
// (x cmp 0), b.{cond}
FlagsCondition MapForCbz(FlagsCondition cond) {
  switch (cond) {
    case kEqual:     // generate CBZ
    case kNotEqual:  // generate CBNZ
      return cond;
    case kUnsignedLessThanOrEqual:  // generate CBZ
      return kEqual;
    case kUnsignedGreaterThan:  // generate CBNZ
      return kNotEqual;
    default:
      UNREACHABLE();
  }
}

void EmitBranchDeoptimizeOrTrap(InstructionSelector* selector,
                                InstructionCode opcode,
                                InstructionOperand value,
                                FlagsContinuation* cont) {
  DCHECK(cont->IsBranch() || cont->IsDeoptimize() || cont->IsTrap());
  if ((cont->IsBranch() && cont->hint() != BranchHint::kNone) ||
      cont->IsDeoptimize()) {
    opcode |= BranchHintField::encode(true);
  }
  selector->EmitWithContinuation(opcode, value, cont);
}

template <int N>
struct CbzOrTbzMatchTrait {};

template <>
struct CbzOrTbzMatchTrait<32> {
  using IntegralType = uint32_t;
  using BinopMatcher = Int32BinopMatcher;
  static constexpr ArchOpcode kTestAndBranchOpcode = kArm64TestAndBranch32;
  static constexpr ArchOpcode kCompareAndBranchOpcode =
      kArm64CompareAndBranch32;
  static constexpr unsigned kSignBit = kWSignBit;
};

template <>
struct CbzOrTbzMatchTrait<64> {
  using IntegralType = uint64_t;
  using BinopMatcher = Int64BinopMatcher;
  static constexpr ArchOpcode kTestAndBranchOpcode = kArm64TestAndBranch;
  static constexpr ArchOpcode kCompareAndBranchOpcode = kArm64CompareAndBranch;
  static constexpr unsigned kSignBit = kXSignBit;
};

// Try to emit TBZ, TBNZ, CBZ or CBNZ for certain comparisons of {node}
// against {value}, depending on the condition.
template <int N>
bool TryEmitCbzOrTbz(InstructionSelector* selector, OpIndex node,
                     typename CbzOrTbzMatchTrait<N>::IntegralType value,
                     OpIndex user, FlagsCondition cond,
                     FlagsContinuation* cont) {
  // Only handle branches, deoptimisations and traps.
  if (!cont->IsBranch() && !cont->IsDeoptimize() && !cont->IsTrap()) {
    return false;
  }

  switch (cond) {
    case kSignedLessThan:
    case kSignedGreaterThanOrEqual: {
      // Here we handle sign tests, aka. comparisons with zero.
      if (value != 0) return false;
      // Deoptimisations are handled like branches: TBZ/TBNZ have a shorter
      // range than conditional branches, but deopt exits normally land
      // within it, and the assembler veneers the rare out-of-range case.
      // Traps keep the conditional branch: wasm functions outgrow the
      // TBZ/TBNZ range more often, and their trap exits all lie past the
      // end of the body.
      if (cont->IsTrap()) return false;
      Arm64OperandGenerator g(selector);
      cont->Overwrite(MapForTbz(cond));

      if (N == 32) {
        const Operation& op = selector->Get(node);
        if (op.Is<Opmask::kFloat64ExtractHighWord32>() &&
            selector->CanCover(user, node)) {
          // SignedLessThan(Float64ExtractHighWord32(x), 0) and
          // SignedGreaterThanOrEqual(Float64ExtractHighWord32(x), 0)
          // essentially check the sign bit of a 64-bit floating point value.
          InstructionOperand temp = g.TempRegister();
          selector->Emit(kArm64U64MoveFloat64, temp,
                         g.UseRegister(op.input(0)));
          selector->EmitWithContinuation(kArm64TestAndBranch, temp,
                                         g.TempImmediate(kDSignBit), cont);
          return true;
        }
      }

      selector->EmitWithContinuation(
          CbzOrTbzMatchTrait<N>::kTestAndBranchOpcode, g.UseRegister(node),
          g.TempImmediate(CbzOrTbzMatchTrait<N>::kSignBit), cont);
      return true;
    }
    case kEqual:
    case kNotEqual: {
      const Operation& op = selector->Get(node);
      if (const WordBinopOp* bitwise_and = op.TryCast<Opmask::kBitwiseAnd>()) {
        // Emit a tbz/tbnz if we are comparing with a single-bit mask:
        //   Branch(WordEqual(WordAnd(x, 1 << N), 1 << N), true, false)
        uint64_t actual_value;
        if ((cont->IsBranch() || cont->IsDeoptimize()) &&
            base::bits::IsPowerOfTwo(value) &&
            selector->MatchUnsignedIntegralConstant(bitwise_and->right(),
                                                    &actual_value) &&
            actual_value == value && selector->CanCover(user, node)) {
          Arm64OperandGenerator g(selector);
          // In the code generator, Equal refers to a bit being cleared. We
          // want the opposite here so negate the condition.
          cont->Negate();
          selector->EmitWithContinuation(
              CbzOrTbzMatchTrait<N>::kTestAndBranchOpcode,
              g.UseRegister(bitwise_and->left()),
              g.TempImmediate(base::bits::CountTrailingZeros(value)), cont);
          return true;
        }
      }
      [[fallthrough]];
    }
    case kUnsignedLessThanOrEqual:
    case kUnsignedGreaterThan: {
      if (value != 0) return false;
      Arm64OperandGenerator g(selector);
      cont->Overwrite(MapForCbz(cond));
      EmitBranchDeoptimizeOrTrap(selector,
                                 CbzOrTbzMatchTrait<N>::kCompareAndBranchOpcode,
                                 g.UseRegister(node), cont);
      return true;
    }
    default:
      return false;
  }
}

// Try to emit TST for some comparisons with powers of 2 and similar cases.
//
// An unsigned number being greater than or equal to 2^i implies that at least
// one of its most significant bits, starting from bit i, is non-zero. This is
// equivalent to applying the mask ~(2^i - 1) to the input number and checking
// if the result is non-zero, which can be expressed using the TST instruction
// and the kNotEqual condition. The advantage is that the mask can be encoded as
// an immediate operand.
//
// Similarly, we can perform the opposite comparison, i.e. an unsigned number
// being less than 2^i, by negating the condition to kEqual. Furthermore, it is
// evident from the mask value that we can apply the same transformation to
// equivalent comparisons with 2^i - 1 by slightly adjusting the conditions that
// we are matching.
bool TryEmitTst(InstructionSelector* selector, OpIndex left, OpIndex right,
                FlagsContinuation* cont) {
  const ConstantOp* constant_op = selector->Get(right).TryCast<ConstantOp>();
  FlagsCondition cond = cont->condition();

  if (constant_op == nullptr) {
    cond = CommuteFlagsCondition(cond);
    constant_op = selector->Get(left).TryCast<ConstantOp>();
    left = right;
  }

  if (constant_op == nullptr || !constant_op->IsIntegral() ||
      cont->IsSelect()) {
    return false;
  }

  DCHECK(constant_op->rep == RegisterRepresentation::Word32() ||
         constant_op->rep == RegisterRepresentation::Word64());

  uint64_t value = constant_op->integral();

  Arm64OperandGenerator g(selector);

  // These cases can also be encoded as immediate operands to the CMN and CMP
  // instructions, so handling them in the fallback code paths simplifies the
  // rest of the function.
  if (g.CanBeImmediate(value, kArithmeticImm) ||
      (constant_op->rep == RegisterRepresentation::Word32() &&
       value == std::numeric_limits<uint32_t>::max())) {
    return false;
  }

  if (base::bits::IsPowerOfTwo(value)) {
    if (cond == kUnsignedGreaterThanOrEqual) {
      cond = kNotEqual;
    } else if (cond == kUnsignedLessThan) {
      cond = kEqual;
    } else {
      return false;
    }

    value--;
  } else if (base::bits::IsPowerOfTwo(value + 1)) {
    if (cond == kUnsignedGreaterThan) {
      cond = kNotEqual;
    } else if (cond == kUnsignedLessThanOrEqual) {
      cond = kEqual;
    } else {
      return false;
    }
  } else {
    return false;
  }

  value = ~value;

  InstructionCode opcode = kArchNop;
  InstructionOperand r;

  if (constant_op->rep == WordRepresentation::Word32()) {
    opcode = kArm64Tst32;
    DCHECK(g.CanBeImmediate(value, kLogical32Imm));
    r = g.UseImmediate(static_cast<uint32_t>(value));
  } else {
    opcode = kArm64Tst;
    DCHECK(g.CanBeImmediate(value, kLogical64Imm));
    r = g.UseImmediate64(value);
  }

  if (cont->IsBranch() && cont->hint() != BranchHint::kNone) {
    opcode |= BranchHintField::encode(true);
  }

  cont->Overwrite(cond);
  selector->EmitWithContinuation(opcode, g.UseRegister(left), r, cont);
  return true;
}

// Shared routine for multiple word compare operations.
void VisitWordCompare(InstructionSelector* selector, OpIndex node,
                      InstructionCode opcode, FlagsContinuation* cont,
                      ImmediateMode immediate_mode) {
  Arm64OperandGenerator g(selector);
  const Operation& op = selector->Get(node);
  DCHECK_EQ(op.input_count, 2);
  auto left = op.input(0);
  auto right = op.input(1);

  if (opcode == kArm64Cmp && TryEmitTst(selector, left, right, cont)) {
    return;
  }

  // If one of the two inputs is an immediate, make sure it's on the right.
  if (!g.CanBeImmediate(right, immediate_mode) &&
      g.CanBeImmediate(left, immediate_mode)) {
    cont->Commute();
    std::swap(left, right);
  }

  int64_t constant;
  if (opcode == kArm64Cmp &&
      selector->MatchSignedIntegralConstant(right, &constant)) {
    if (TryEmitCbzOrTbz<64>(selector, left, constant, node, cont->condition(),
                            cont)) {
      return;
    }
  }

  VisitCompare(selector, opcode, g.UseRegister(left),
               g.UseOperand(right, immediate_mode), cont);
}

static bool TryEmitMaxMin(InstructionSelector* selector,
                          FlagsContinuation* cont, RegisterRepresentation rep,
                          OpIndex lhs, OpIndex rhs) {
  if (!CpuFeatures::IsSupported(CSSC) || !cont->IsSelect()) {
    return false;
  }

  const FlagsCondition cond = cont->condition();
  const OpIndex false_value = cont->false_value();
  const OpIndex true_value = cont->true_value();

  // Try to match one of:
  //
  // Select(Cmp(x, y), x, y)
  // Select(Cmp(x, y), y, x)
  //
  // where Cmp is either >, >=, <, or <=, covering all 32-/64-bit
  // signed/unsigned variants
  if ((lhs != false_value || rhs != true_value) &&
      (lhs != true_value || rhs != false_value)) {
    return false;
  }

  // The min/max instruction has the same width as the comparison, so only use
  // it if the Select has that width too.
  if (selector->Cast<SelectOp>(cont->result()).rep != rep) {
    return false;
  }

  bool is_signed = false;
  const bool lhs_is_true_value = lhs == true_value;
  ArchOpcode opcode = kArchNop;

  switch (cond) {
    case kSignedGreaterThan:
    case kSignedGreaterThanOrEqual:
      is_signed = true;
      opcode = lhs_is_true_value ? kArm64Smax64 : kArm64Smin64;
      break;
    case kSignedLessThan:
    case kSignedLessThanOrEqual:
      is_signed = true;
      opcode = lhs_is_true_value ? kArm64Smin64 : kArm64Smax64;
      break;
    case kUnsignedGreaterThan:
    case kUnsignedGreaterThanOrEqual:
      opcode = lhs_is_true_value ? kArm64Umax64 : kArm64Umin64;
      break;
    case kUnsignedLessThan:
    case kUnsignedLessThanOrEqual:
      opcode = lhs_is_true_value ? kArm64Umin64 : kArm64Umax64;
      break;
    default:
      return false;
  }

  if (rep == RegisterRepresentation::Word32()) {
    switch (opcode) {
      case kArm64Smax64:
        opcode = kArm64Smax32;
        break;
      case kArm64Smin64:
        opcode = kArm64Smin32;
        break;
      case kArm64Umax64:
        opcode = kArm64Umax32;
        break;
      case kArm64Umin64:
        opcode = kArm64Umin32;
        break;
      default:
        UNREACHABLE();
    }
  } else {
    DCHECK_EQ(rep, RegisterRepresentation::Word64());
  }

  Arm64OperandGenerator g(selector);

  if (!g.IsIntegerConstant(rhs)) {
    std::swap(lhs, rhs);
  }

  InstructionOperand inputs[2] = {
      g.UseRegister(lhs), g.UseOperand(rhs, is_signed ? kImm8 : kUImm8)};
  InstructionOperand output = g.DefineAsRegister(cont->result());

  selector->Emit(opcode, 1, &output, 2, inputs);
  return true;
}

void VisitWord32Compare(InstructionSelector* selector, OpIndex node,
                        FlagsContinuation* cont) {
  const Operation& compare = selector->Get(node);
  DCHECK_GE(compare.input_count, 2);
  OpIndex lhs = compare.input(0);
  OpIndex rhs = compare.input(1);
  FlagsCondition cond = cont->condition();

  if (uint64_t constant;
      selector->MatchUnsignedIntegralConstant(rhs, &constant) &&
      TryEmitCbzOrTbz<32>(selector, lhs, static_cast<uint32_t>(constant), node,
                          cond, cont)) {
    return;
  }
  if (uint64_t constant;
      selector->MatchUnsignedIntegralConstant(lhs, &constant) &&
      TryEmitCbzOrTbz<32>(selector, rhs, static_cast<uint32_t>(constant), node,
                          CommuteFlagsCondition(cond), cont)) {
    return;
  }

  const Operation& left = selector->Get(lhs);
  const Operation& right = selector->Get(rhs);
  ArchOpcode opcode = kArm64Cmp32;
  ImmediateMode immediate_mode = kArithmeticImm;

  if (selector->MatchIntegralZero(rhs) &&
      (left.Is<Opmask::kWord32Add>() || left.Is<Opmask::kWord32BitwiseAnd>())) {
    // Emit flag setting add/and instructions for comparisons against zero.
    if (CanUseFlagSettingBinop(cond)) {
      MaybeReplaceCmpZeroWithFlagSettingBinop(selector, &node, lhs, &opcode,
                                              cond, cont, &immediate_mode);
    }
  } else if (selector->MatchIntegralZero(lhs) &&
             (right.Is<Opmask::kWord32Add>() ||
              right.Is<Opmask::kWord32BitwiseAnd>())) {
    // Same as above, but we need to commute the condition before we
    // continue with the rest of the checks.
    FlagsCondition commuted_cond = CommuteFlagsCondition(cond);
    if (CanUseFlagSettingBinop(commuted_cond)) {
      MaybeReplaceCmpZeroWithFlagSettingBinop(
          selector, &node, rhs, &opcode, commuted_cond, cont, &immediate_mode);
    }
  } else if (right.Is<Opmask::kWord32Sub>() &&
             (cond == kEqual || cond == kNotEqual)) {
    const WordBinopOp& sub = right.Cast<WordBinopOp>();
    if (selector->MatchIntegralZero(sub.left())) {
      // For a given compare(x, 0 - y) where compare is kEqual or kNotEqual,
      // it can be expressed as cmn(x, y).
      opcode = kArm64Cmn32;
      VisitBinopImpl(selector, node, lhs, sub.right(),
                     RegisterRepresentation::Word32(), opcode, immediate_mode,
                     cont);
      return;
    }
  } else if (TryEmitMaxMin(selector, cont, RegisterRepresentation::Word32(),
                           lhs, rhs)) {
    return;
  } else if (TryEmitTst(selector, lhs, rhs, cont)) {
    return;
  }

  VisitBinop(selector, node, RegisterRepresentation::Word32(), opcode,
             immediate_mode, cont);
}

void VisitWordTest(InstructionSelector* selector, OpIndex node,
                   InstructionCode opcode, FlagsContinuation* cont) {
  Arm64OperandGenerator g(selector);
  VisitCompare(selector, opcode, g.UseRegister(node), g.UseRegister(node),
               cont);
}

void VisitWord32Test(InstructionSelector* selector, OpIndex node,
                     FlagsContinuation* cont) {
  VisitWordTest(selector, node, kArm64Tst32, cont);
}

void VisitWord64Test(InstructionSelector* selector, OpIndex node,
                     FlagsContinuation* cont) {
  VisitWordTest(selector, node, kArm64Tst, cont);
}

struct TestAndBranchMatcherTurboshaft {
  TestAndBranchMatcherTurboshaft(InstructionSelector* selector,
                                 const WordBinopOp& binop)
      : selector_(selector), binop_(binop) {
    Initialize();
  }

  bool Matches() const { return matches_; }

  unsigned bit() const {
    DCHECK(Matches());
    return bit_;
  }

 private:
  void Initialize() {
    if (binop_.kind != WordBinopOp::Kind::kBitwiseAnd) return;
    uint64_t value{0};
    if (!selector_->MatchUnsignedIntegralConstant(binop_.right(), &value) ||
        !base::bits::IsPowerOfTwo(value)) {
      return;
    }
    // All preconditions for TBZ/TBNZ matched.
    matches_ = true;
    bit_ = base::bits::CountTrailingZeros(value);
  }

  InstructionSelector* selector_;
  const WordBinopOp& binop_;
  bool matches_ = false;
  unsigned bit_ = 0;
};

// Shared routine for multiple float32 compare operations.
void VisitFloat32Compare(InstructionSelector* selector, OpIndex node,
                         FlagsContinuation* cont) {
  Arm64OperandGenerator g(selector);
  const ComparisonOp& op = selector->Get(node).template Cast<ComparisonOp>();
  OpIndex left = op.left();
  OpIndex right = op.right();
  if (selector->MatchZero(right)) {
    VisitCompare(selector, kArm64Float32Cmp, g.UseRegister(left),
                 g.UseImmediate(right), cont);
  } else if (selector->MatchZero(left)) {
    cont->Commute();
    VisitCompare(selector, kArm64Float32Cmp, g.UseRegister(right),
                 g.UseImmediate(left), cont);
  } else {
    VisitCompare(selector, kArm64Float32Cmp, g.UseRegister(left),
                 g.UseRegister(right), cont);
  }
}

// Shared routine for multiple float64 compare operations.
void VisitFloat64Compare(InstructionSelector* selector, OpIndex node,
                         FlagsContinuation* cont) {
  Arm64OperandGenerator g(selector);
  const Operation& compare = selector->Get(node);
  DCHECK(compare.Is<ComparisonOp>());
  OpIndex lhs = compare.input(0);
  OpIndex rhs = compare.input(1);
  if (selector->MatchZero(rhs)) {
    VisitCompare(selector, kArm64Float64Cmp, g.UseRegister(lhs),
                 g.UseImmediate(rhs), cont);
  } else if (selector->MatchZero(lhs)) {
    cont->Commute();
    VisitCompare(selector, kArm64Float64Cmp, g.UseRegister(rhs),
                 g.UseImmediate(lhs), cont);
  } else {
    VisitCompare(selector, kArm64Float64Cmp, g.UseRegister(lhs),
                 g.UseRegister(rhs), cont);
  }
}

void VisitAtomicExchange(InstructionSelector* selector, OpIndex node,
                         ArchOpcode opcode, AtomicWidth width,
                         MemoryAccessKind access_kind) {
  using OpIndex = OpIndex;
  const AtomicRMWOp& atomic_op = selector->Cast<AtomicRMWOp>(node);
  Arm64OperandGenerator g(selector);
  OpIndex base = atomic_op.base();
  OpIndex index = atomic_op.index();
  OpIndex value = atomic_op.value();
  InstructionOperand inputs[3];
  if (opcode == kAtomicExchangeWithWriteBarrier) {
    // All inputs registers need to be non-aliasing with the temp registers as
    // the original inputs are still needed when emitting the write barrier.
    inputs[0] = g.UseUniqueRegister(base);
    inputs[1] = g.UseUniqueRegister(index);
    inputs[2] = g.UseUniqueRegister(value);
  } else {
    inputs[0] = g.UseRegister(base);
    inputs[1] = g.UseRegister(index);
    inputs[2] = g.UseUniqueRegister(value);
  }
  InstructionOperand outputs[] = {g.DefineAsRegister(node)};
  InstructionCode code = opcode | AddressingModeField::encode(kMode_MRR) |
                         AtomicWidthField::encode(width);
  if (access_kind == MemoryAccessKind::kTrapping) {
    code |= AccessModeField::encode(kMemoryAccessTrapping);
  }
  if (CpuFeatures::IsSupported(LSE)) {
    InstructionOperand temps[] = {g.TempRegister()};
    selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                   arraysize(temps), temps);
  } else {
    InstructionOperand temps[] = {g.TempRegister(), g.TempRegister()};
    selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                   arraysize(temps), temps);
  }
}

void VisitAtomicCompareExchange(InstructionSelector* selector, OpIndex node,
                                ArchOpcode opcode, AtomicWidth width,
                                MemoryAccessKind access_kind) {
  using OpIndex = OpIndex;
  Arm64OperandGenerator g(selector);
  const AtomicRMWOp& atomic_op = selector->Cast<AtomicRMWOp>(node);
  OpIndex base = atomic_op.base();
  OpIndex index = atomic_op.index();
  OpIndex old_value = atomic_op.expected().value();
  OpIndex new_value = atomic_op.value();
  bool has_write_barrier = opcode == kAtomicCompareExchangeWithWriteBarrier;
  InstructionOperand inputs[] = {
      has_write_barrier ? g.UseUniqueRegister(base) : g.UseRegister(base),
      has_write_barrier ? g.UseUniqueRegister(index) : g.UseRegister(index),
      g.UseUniqueRegister(old_value), g.UseUniqueRegister(new_value)};
  // When LSE is supported, CAS uses the same register for the |old_value| and
  // output result. However, to avoid special cases, we let them be different
  // registers at the expense of an extra mov instruction.
  InstructionOperand outputs[] = {g.DefineAsRegister(node)};
  InstructionCode code = opcode | AddressingModeField::encode(kMode_MRR) |
                         AtomicWidthField::encode(width);
  if (access_kind == MemoryAccessKind::kTrapping) {
    code |= AccessModeField::encode(kMemoryAccessTrapping);
  }
  if (CpuFeatures::IsSupported(LSE)) {
    InstructionOperand temps[] = {g.TempRegister()};
    selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                   arraysize(temps), temps);
  } else {
    InstructionOperand temps[] = {g.TempRegister(), g.TempRegister()};
    selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                   arraysize(temps), temps);
  }
}

void VisitAtomicLoad(InstructionSelector* selector, OpIndex node,
                     AtomicWidth width) {
  using OpIndex = OpIndex;
  Arm64OperandGenerator g(selector);
  auto load = selector->load_view(node);
  OpIndex base = load.base();
  OpIndex index = load.index();
  InstructionOperand inputs[] = {g.UseRegister(base), g.UseRegister(index)};
  InstructionOperand outputs[] = {g.DefineAsRegister(node)};
  InstructionOperand temps[] = {g.TempRegister()};

  // The memory order is ignored as both acquire and sequentially consistent
  // loads can emit LDAR.
  // https://www.cl.cam.ac.uk/~pes20/cpp/cpp0xmappings.html
  LoadRepresentation load_rep = load.loaded_rep();
  InstructionCode code;
  switch (load_rep.representation()) {
    case MachineRepresentation::kWord8:
      DCHECK_IMPLIES(load_rep.IsSigned(), width == AtomicWidth::kWord32);
      code = load_rep.IsSigned() ? kAtomicLoadInt8 : kAtomicLoadUint8;
      break;
    case MachineRepresentation::kWord16:
      DCHECK_IMPLIES(load_rep.IsSigned(), width == AtomicWidth::kWord32);
      code = load_rep.IsSigned() ? kAtomicLoadInt16 : kAtomicLoadUint16;
      break;
    case MachineRepresentation::kWord32:
      code = kAtomicLoadWord32;
      break;
    case MachineRepresentation::kWord64:
      code = kArm64Word64AtomicLoadUint64;
      break;
#ifdef V8_COMPRESS_POINTERS
    case MachineRepresentation::kTaggedSigned:
      code = kArm64LdarDecompressTaggedSigned;
      break;
    case MachineRepresentation::kTaggedPointer:
      code = kArm64LdarDecompressTagged;
      break;
    case MachineRepresentation::kTagged:
      code = kArm64LdarDecompressTagged;
      break;
#else
    case MachineRepresentation::kTaggedSigned:   // Fall through.
    case MachineRepresentation::kTaggedPointer:  // Fall through.
    case MachineRepresentation::kTagged:
      if (kTaggedSize == 8) {
        code = kArm64Word64AtomicLoadUint64;
      } else {
        code = kAtomicLoadWord32;
      }
      break;
#endif
    case MachineRepresentation::kCompressedPointer:  // Fall through.
    case MachineRepresentation::kCompressed:
      DCHECK(COMPRESS_POINTERS_BOOL);
      code = kAtomicLoadWord32;
      break;
    default:
      UNREACHABLE();
  }

  if (load.is_trapping()) {
    code |= AccessModeField::encode(kMemoryAccessTrapping);
  }

  code |=
      AddressingModeField::encode(kMode_MRR) | AtomicWidthField::encode(width);
  selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                 arraysize(temps), temps);
}

AtomicStoreParameters AtomicStoreParametersOf(InstructionSelector* selector,
                                              OpIndex node) {
  auto store = selector->store_view(node);
  return AtomicStoreParameters(store.stored_rep().representation(),
                               store.stored_rep().write_barrier_kind(),
                               store.memory_order().value(),
                               store.access_kind());
}

void VisitAtomicStore(InstructionSelector* selector, OpIndex node,
                      AtomicWidth width) {
  using OpIndex = OpIndex;
  Arm64OperandGenerator g(selector);
  auto store = selector->store_view(node);
  OpIndex base = store.base();
  OpIndex index = store.index().value();
  OpIndex value = store.value();
  DCHECK_EQ(store.displacement(), 0);

  // The memory order is ignored as both release and sequentially consistent
  // stores can emit STLR.
  // https://www.cl.cam.ac.uk/~pes20/cpp/cpp0xmappings.html
  AtomicStoreParameters store_params = AtomicStoreParametersOf(selector, node);
  WriteBarrierKind write_barrier_kind = store_params.write_barrier_kind();
  MachineRepresentation rep = store_params.representation();

  if (v8_flags.enable_unconditional_write_barriers &&
      CanBeTaggedOrCompressedPointer(rep)) {
    write_barrier_kind = kFullWriteBarrier;
  }

  InstructionOperand inputs[] = {g.UseUniqueRegister(base),
                                 g.UseUniqueRegister(index),
                                 g.UseUniqueRegister(value)};
  InstructionOperand temps[2] = {g.TempRegister()};
  size_t temp_count = 1;
  InstructionCode code;

  if (write_barrier_kind != kNoWriteBarrier &&
      !v8_flags.disable_write_barriers) {
    DCHECK(CanBeTaggedOrCompressedPointer(rep) ||
           (write_barrier_kind == kSkippedWriteBarrier &&
            rep == MachineRepresentation::kTaggedSigned));
    DCHECK_EQ(AtomicWidthSize(width), kTaggedSize);

    if (write_barrier_kind == kSkippedWriteBarrier) {
      code = kArchAtomicStoreSkippedWriteBarrier;
      code |=
          CheckSmiField::encode(rep == MachineRepresentation::kTaggedSigned);
      // The inline Smi check doesn't need a scratch register.
      if (!CheckSmiField::decode(code)) {
        temps[temp_count++] = g.TempRegister();
      }
    } else {
      RecordWriteMode record_write_mode =
          WriteBarrierKindToRecordWriteMode(write_barrier_kind);
      code = kArchAtomicStoreWithWriteBarrier;
      code |= RecordWriteModeField::encode(record_write_mode);
    }
  } else {
    switch (rep) {
      case MachineRepresentation::kWord8:
        code = kAtomicStoreWord8;
        break;
      case MachineRepresentation::kWord16:
        code = kAtomicStoreWord16;
        break;
      case MachineRepresentation::kWord32:
        code = kAtomicStoreWord32;
        break;
      case MachineRepresentation::kWord64:
        DCHECK_EQ(width, AtomicWidth::kWord64);
        code = kArm64Word64AtomicStoreWord64;
        break;
      case MachineRepresentation::kTaggedSigned:   // Fall through.
      case MachineRepresentation::kTaggedPointer:  // Fall through.
      case MachineRepresentation::kTagged:
        DCHECK_EQ(AtomicWidthSize(width), kTaggedSize);
        code = kArm64StlrCompressTagged;
        break;
      case MachineRepresentation::kCompressedPointer:  // Fall through.
      case MachineRepresentation::kCompressed:
        CHECK(COMPRESS_POINTERS_BOOL);
        DCHECK_EQ(width, AtomicWidth::kWord32);
        code = kArm64StlrCompressTagged;
        break;
      default:
        UNREACHABLE();
    }
    code |= AtomicWidthField::encode(width);
  }

  if (store_params.kind() == MemoryAccessKind::kTrapping) {
    code |= AccessModeField::encode(kMemoryAccessTrapping);
  }

  code |= AddressingModeField::encode(kMode_MRR);
  selector->Emit(code, 0, nullptr, arraysize(inputs), inputs, temp_count,
                 temps);
}

void VisitAtomicBinop(InstructionSelector* selector, OpIndex node,
                      ArchOpcode opcode, AtomicWidth width,
                      MemoryAccessKind access_kind) {
  using OpIndex = OpIndex;
  Arm64OperandGenerator g(selector);
  const AtomicRMWOp& atomic_op = selector->Cast<AtomicRMWOp>(node);
  OpIndex base = atomic_op.base();
  OpIndex index = atomic_op.index();
  OpIndex value = atomic_op.value();
  AddressingMode addressing_mode = kMode_MRR;
  InstructionOperand inputs[] = {g.UseRegister(base), g.UseRegister(index),
                                 g.UseUniqueRegister(value)};
  InstructionOperand outputs[] = {g.DefineAsRegister(node)};
  InstructionCode code = opcode | AddressingModeField::encode(addressing_mode) |
                         AtomicWidthField::encode(width);
  if (access_kind == MemoryAccessKind::kTrapping) {
    code |= AccessModeField::encode(kMemoryAccessTrapping);
  }

  if (CpuFeatures::IsSupported(LSE)) {
    InstructionOperand temps[] = {g.TempRegister()};
    selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                   arraysize(temps), temps);
  } else {
    InstructionOperand temps[] = {g.TempRegister(), g.TempRegister(),
                                  g.TempRegister()};
    selector->Emit(code, arraysize(outputs), outputs, arraysize(inputs), inputs,
                   arraysize(temps), temps);
  }
}

}  // namespace

void InstructionSelector::VisitWordCompareZero(OpIndex user, OpIndex value,
                                               FlagsContinuation* cont) {
  Arm64OperandGenerator g(this);
  // Try to combine with comparisons against 0 by simply inverting the branch.
  ConsumeEqualZero(&user, &value, cont);

  // Remove Word64->Word32 truncation.
  bool needs_truncation = false;
  if (V<Word64> value64;
      MatchTruncateWord64ToWord32(value, &value64) && CanCover(user, value)) {
    user = value;
    value = value64;
    needs_truncation = true;
  }

  // Try to match bit checks to create TBZ/TBNZ instructions.
  // Unlike the switch below, CanCover check is not needed here.
  // If there are several uses of the given operation, we will generate a TBZ
  // instruction for each. This is useful even if there are other uses of the
  // arithmetic result, because it moves dependencies further back.
  // Deoptimizations take this path too: their exits are laid out at the end
  // of the code and are normally within TBZ/TBNZ range; when a function
  // outgrows it, the assembler routes the branch through a veneer.
  const Operation& value_op = Get(value);

  if (cont->IsBranch() || cont->IsDeoptimize()) {
    if (value_op.Is<Opmask::kWord64Equal>()) {
      const ComparisonOp& equal = value_op.Cast<ComparisonOp>();
      if (MatchIntegralZero(equal.right())) {
        const WordBinopOp* left_binop =
            Get(equal.left()).TryCast<WordBinopOp>();
        if (left_binop) {
          TestAndBranchMatcherTurboshaft matcher(this, *left_binop);
          if (matcher.Matches()) {
            // If the mask has only one bit set, we can use tbz/tbnz.
            DCHECK((cont->condition() == kEqual) ||
                   (cont->condition() == kNotEqual));
            Arm64OperandGenerator gen(this);
            cont->OverwriteAndNegateIfEqual(kEqual);
            EmitWithContinuation(kArm64TestAndBranch,
                                 gen.UseRegister(left_binop->left()),
                                 gen.TempImmediate(matcher.bit()), cont);
            return;
          }
        }
      }
    }

    if (const WordBinopOp* value_binop = value_op.TryCast<WordBinopOp>()) {
      TestAndBranchMatcherTurboshaft matcher(this, *value_binop);
      if (matcher.Matches() && (!needs_truncation || matcher.bit() < 32)) {
        // If the mask has only one bit set, we can use tbz/tbnz.
        DCHECK((cont->condition() == kEqual) ||
               (cont->condition() == kNotEqual));
        InstructionCode opcode = value_binop->rep.MapTaggedToWord() ==
                                             RegisterRepresentation::Word32() ||
                                         needs_truncation
                                     ? kArm64TestAndBranch32
                                     : kArm64TestAndBranch;
        Arm64OperandGenerator gen(this);
        EmitWithContinuation(opcode, gen.UseRegister(value_binop->left()),
                             gen.TempImmediate(matcher.bit()), cont);
        return;
      }
    }
  }

  if (CanCover(user, value)) {
    if (const ComparisonOp* comparison = value_op.TryCast<ComparisonOp>()) {
      switch (comparison->rep.MapTaggedToWord().value()) {
        case RegisterRepresentation::Word32():
          cont->OverwriteAndNegateIfEqual(
              GetComparisonFlagCondition(*comparison));
          return VisitWord32Compare(this, value, cont);

        case RegisterRepresentation::Word64():
          cont->OverwriteAndNegateIfEqual(
              GetComparisonFlagCondition(*comparison));

          if (comparison->kind == ComparisonOp::Kind::kEqual) {
            const Operation& left_op = Get(comparison->left());
            if (MatchIntegralZero(comparison->right()) &&
                left_op.Is<Opmask::kWord64BitwiseAnd>() &&
                CanCover(value, comparison->left())) {
              return VisitWordCompare(this, comparison->left(), kArm64Tst, cont,
                                      kLogical64Imm);
            }
          } else if (TryEmitMaxMin(this, cont, RegisterRepresentation::Word64(),
                                   comparison->left(), comparison->right())) {
            return;
          }
          return VisitWordCompare(this, value, kArm64Cmp, cont, kArithmeticImm);

        case RegisterRepresentation::Float32():
          switch (comparison->kind) {
            case ComparisonOp::Kind::kEqual:
              cont->OverwriteAndNegateIfEqual(kEqual);
              return VisitFloat32Compare(this, value, cont);
            case ComparisonOp::Kind::kSignedLessThan:
              cont->OverwriteAndNegateIfEqual(kFloatLessThan);
              return VisitFloat32Compare(this, value, cont);
            case ComparisonOp::Kind::kSignedLessThanOrEqual:
              cont->OverwriteAndNegateIfEqual(kFloatLessThanOrEqual);
              return VisitFloat32Compare(this, value, cont);
            default:
              UNREACHABLE();
          }

        case RegisterRepresentation::Float64():
          switch (comparison->kind) {
            case ComparisonOp::Kind::kEqual:
              cont->OverwriteAndNegateIfEqual(kEqual);
              return VisitFloat64Compare(this, value, cont);
            case ComparisonOp::Kind::kSignedLessThan:
              cont->OverwriteAndNegateIfEqual(kFloatLessThan);
              return VisitFloat64Compare(this, value, cont);
            case ComparisonOp::Kind::kSignedLessThanOrEqual:
              cont->OverwriteAndNegateIfEqual(kFloatLessThanOrEqual);
              return VisitFloat64Compare(this, value, cont);
            default:
              UNREACHABLE();
          }

        default:
          break;
      }
    } else if (const ProjectionOp* projection =
                   value_op.TryCast<ProjectionOp>()) {
      // Check if this is the overflow output projection of an
      // <Operation>WithOverflow node.
      if (projection->index == 1u) {
        // We cannot combine the <Operation>WithOverflow with this branch
        // unless the 0th projection (the use of the actual value of the
        // <Operation> is either nullptr, which means there's no use of the
        // actual value, or was already defined, which means it is scheduled
        // *AFTER* this branch).
        OpIndex node = projection->input();
        if (const OverflowCheckedBinopOp* binop =
                TryCast<OverflowCheckedBinopOp>(node);
            binop && CanDoBranchIfOverflowFusion(node)) {
          const bool is64 = binop->rep == WordRepresentation::Word64();
          switch (binop->kind) {
            case OverflowCheckedBinopOp::Kind::kSignedAdd:
              cont->OverwriteAndNegateIfEqual(kOverflow);
              return VisitBinop(this, node, binop->rep,
                                is64 ? kArm64Add : kArm64Add32, kArithmeticImm,
                                cont);
            case OverflowCheckedBinopOp::Kind::kSignedSub:
              cont->OverwriteAndNegateIfEqual(kOverflow);
              return VisitBinop(this, node, binop->rep,
                                is64 ? kArm64Sub : kArm64Sub32, kArithmeticImm,
                                cont);
            case OverflowCheckedBinopOp::Kind::kSignedMul:
              if (is64) {
                // ARM64 doesn't set the overflow flag for multiplication, so
                // we need to test on kNotEqual. Here is the code sequence
                // used:
                //   mul result, left, right
                //   smulh high, left, right
                //   cmp high, result, asr 63
                cont->OverwriteAndNegateIfEqual(kNotEqual);
                return EmitInt64MulWithOverflow(this, node, cont);
              } else {
                // ARM64 doesn't set the overflow flag for multiplication, so
                // we need to test on kNotEqual. Here is the code sequence
                // used:
                //   smull result, left, right
                //   cmp result.X(), Operand(result, SXTW)
                cont->OverwriteAndNegateIfEqual(kNotEqual);
                return EmitInt32MulWithOverflow(this, node, cont);
              }
          }
        }
      }
    } else if (value_op.Is<Opmask::kWord32Add>()) {
      return VisitWordCompare(this, value, kArm64Cmn32, cont, kArithmeticImm);
    } else if (value_op.Is<Opmask::kWord32Sub>()) {
      return VisitWord32Compare(this, value, cont);
    } else if (value_op.Is<Opmask::kWord32BitwiseAnd>()) {
      if (TryMatchConditionalCompareChain(this, zone(), value, cont)) {
        return;
      }
      return VisitWordCompare(this, value, kArm64Tst32, cont, kLogical32Imm);
    } else if (value_op.Is<Opmask::kWord64BitwiseAnd>()) {
      InstructionCode opcode = needs_truncation ? kArm64Tst32 : kArm64Tst;
      ImmediateMode immediate_mode =
          needs_truncation ? kLogical32Imm : kLogical64Imm;
      return VisitWordCompare(this, value, opcode, cont, immediate_mode);
    } else if (value_op.Is<Opmask::kWord32BitwiseOr>()) {
      if (TryMatchConditionalCompareChain(this, zone(), value, cont)) {
        return;
      }
    } else if (value_op.Is<StackPointerGreaterThanOp>()) {
      cont->OverwriteAndNegateIfEqual(kStackPointerGreaterThanCondition);
      return VisitStackPointerGreaterThan(value, cont);
    }
  }

  // Branch could not be combined with a compare, compare against 0 and
  // branch.
  if (cont->IsBranch()) {
    Emit(cont->Encode(kArm64CompareAndBranch32), g.NoOutput(),
         g.UseRegister(value), g.Label(cont->true_block()),
         g.Label(cont->false_block()));
  } else if (cont->IsDeoptimize() || cont->IsTrap()) {
    // Deoptimization and trap checks compare-and-branch too, saving the
    // tst: their exits are laid out at the end of the code, within
    // cbz/cbnz range (the same range as the conditional branch), and
    // AssembleArchDeoptBranch and AssembleArchTrap assemble this pseudo
    // instruction exactly as AssembleArchBranch does.
    EmitWithContinuation(kArm64CompareAndBranch32, g.UseRegister(value), cont);
  } else {
    VisitCompare(this, cont->Encode(kArm64Tst32), g.UseRegister(value),
                 g.UseRegister(value), cont);
  }
}

void InstructionSelector::VisitSwitch(OpIndex node, const SwitchInfo& sw) {
  Arm64OperandGenerator g(this);
  const SwitchOp& op = Cast<SwitchOp>(node);
  InstructionOperand value_operand = g.UseRegister(op.input());

  // Emit either ArchTableSwitch or ArchBinarySearchSwitch.
  if (enable_switch_jump_table_) {
    static const size_t kMaxTableSwitchValueRange = 2 << 16;
    size_t table_space_cost = 4 + sw.value_range();
    size_t table_time_cost = 3;
    size_t lookup_space_cost = 3 + 2 * sw.case_count();
    size_t lookup_time_cost = sw.case_count();
    if (sw.case_count() > 4 &&
        table_space_cost + 3 * table_time_cost <=
            lookup_space_cost + 3 * lookup_time_cost &&
        sw.min_value() > std::numeric_limits<int32_t>::min() &&
        sw.value_range() <= kMaxTableSwitchValueRange) {
      InstructionOperand index_operand = value_operand;
      if (sw.min_value()) {
        index_operand = g.TempRegister();
        Emit(kArm64Sub32, index_operand, value_operand,
             g.TempImmediate(sw.min_value()));
      } else {
        // Smis top bits are undefined, so zero-extend if not already done so.
        if (!ZeroExtendsWord32ToWord64(op.input())) {
          index_operand = g.TempRegister();
          Emit(kArm64Mov32, index_operand, value_operand);
        }
      }
      // Generate a table lookup.
      return EmitTableSwitch(sw, index_operand);
    }
  }

  // Generate a tree of conditional jumps.
  return EmitBinarySearchSwitch(sw, value_operand);
}

void InstructionSelector::VisitWord32Equal(OpIndex node) {
  const Operation& equal = Get(node);
  DCHECK(equal.Is<ComparisonOp>());
  OpIndex left = equal.input(0);
  OpIndex right = equal.input(1);
  OpIndex user = node;
  FlagsContinuation cont = FlagsContinuation::ForSet(kEqual, node);

  if (MatchZero(right)) {
    OpIndex value = left;
    if (CanCover(user, value)) {
      const Operation& value_op = Get(value);
      if (value_op.Is<Opmask::kWord32Add>() ||
          value_op.Is<Opmask::kWord32BitwiseAnd>()) {
        return VisitWord32Compare(this, node, &cont);
      }
      if (value_op.Is<Opmask::kWord32Sub>()) {
        return VisitWordCompare(this, value, kArm64Cmp32, &cont,
                                kArithmeticImm);
      }
      if (value_op.Is<Opmask::kWord32Equal>()) {
        // Word32Equal(Word32Equal(x, y), 0) => Word32Compare(x, y, ne).
        // A new FlagsContinuation is needed as instead of generating the result
        // for {node}, it is generated for {value}.
        FlagsContinuation cont = FlagsContinuation::ForSet(kEqual, value);
        cont.Negate();
        VisitWord32Compare(this, value, &cont);
        EmitIdentity(node);
        return;
      }
      return VisitWord32Test(this, value, &cont);
    }
  }

  if (isolate() && (V8_STATIC_ROOTS_BOOL ||
                    (COMPRESS_POINTERS_BOOL && !isolate()->bootstrapper()))) {
    Arm64OperandGenerator g(this);
    const RootsTable& roots_table = isolate()->roots_table();
    RootIndex root_index;
    Handle<HeapObject> heap_object;
    // HeapConstants and CompressedHeapConstants can be treated the same when
    // using them as an input to a 32-bit comparison. Check whether either is
    // present.
    if (MatchHeapConstant(right, &heap_object) && !heap_object.is_null() &&
        roots_table.IsRootHandle(heap_object, &root_index)) {
      if (RootsTable::IsReadOnly(root_index)) {
        Tagged_t ptr =
            MacroAssemblerBase::ReadOnlyRootPtr(root_index, isolate());
        if (g.CanBeImmediate(ptr, ImmediateMode::kArithmeticImm)) {
          return VisitCompare(this, kArm64Cmp32, g.UseRegister(left),
                              g.TempImmediate(ptr), &cont);
        }
      }
    }
  }
  VisitWord32Compare(this, node, &cont);
}

void InstructionSelector::VisitInt32LessThan(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kSignedLessThan, node);
  VisitWord32Compare(this, node, &cont);
}

void InstructionSelector::VisitInt32LessThanOrEqual(OpIndex node) {
  FlagsContinuation cont =
      FlagsContinuation::ForSet(kSignedLessThanOrEqual, node);
  VisitWord32Compare(this, node, &cont);
}

void InstructionSelector::VisitUint32LessThan(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kUnsignedLessThan, node);
  VisitWord32Compare(this, node, &cont);
}

void InstructionSelector::VisitUint32LessThanOrEqual(OpIndex node) {
  FlagsContinuation cont =
      FlagsContinuation::ForSet(kUnsignedLessThanOrEqual, node);
  VisitWord32Compare(this, node, &cont);
}

void InstructionSelector::VisitWord64Equal(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kEqual, node);
  const ComparisonOp& equal = this->Get(node).template Cast<ComparisonOp>();
  DCHECK_EQ(equal.kind, ComparisonOp::Kind::kEqual);
  if (this->MatchIntegralZero(equal.right()) && CanCover(node, equal.left())) {
    if (this->Get(equal.left()).template Is<Opmask::kWord64BitwiseAnd>()) {
      return VisitWordCompare(this, equal.left(), kArm64Tst, &cont,
                              kLogical64Imm);
    }
    return VisitWord64Test(this, equal.left(), &cont);
  }
    VisitWordCompare(this, node, kArm64Cmp, &cont, kArithmeticImm);
}

void InstructionSelector::VisitInt32AddWithOverflow(OpIndex node) {
  OptionalOpIndex ovf = FindProjection(node, 1);
  if (ovf.valid() && IsUsed(ovf.value())) {
    FlagsContinuation cont = FlagsContinuation::ForSet(kOverflow, ovf.value());
    return VisitBinop(this, node, RegisterRepresentation::Word32(), kArm64Add32,
                      kArithmeticImm, &cont);
  }
  FlagsContinuation cont;
  VisitBinop(this, node, RegisterRepresentation::Word32(), kArm64Add32,
             kArithmeticImm, &cont);
}

void InstructionSelector::VisitInt32SubWithOverflow(OpIndex node) {
  OptionalOpIndex ovf = FindProjection(node, 1);
  if (ovf.valid()) {
    FlagsContinuation cont = FlagsContinuation::ForSet(kOverflow, ovf.value());
    return VisitBinop(this, node, RegisterRepresentation::Word32(), kArm64Sub32,
                      kArithmeticImm, &cont);
  }
  FlagsContinuation cont;
  VisitBinop(this, node, RegisterRepresentation::Word32(), kArm64Sub32,
             kArithmeticImm, &cont);
}

void InstructionSelector::VisitInt32MulWithOverflow(OpIndex node) {
  OptionalOpIndex ovf = FindProjection(node, 1);
  if (ovf.valid()) {
    // ARM64 doesn't set the overflow flag for multiplication, so we need to
    // test on kNotEqual. Here is the code sequence used:
    //   smull result, left, right
    //   cmp result.X(), Operand(result, SXTW)
    FlagsContinuation cont = FlagsContinuation::ForSet(kNotEqual, ovf.value());
    return EmitInt32MulWithOverflow(this, node, &cont);
  }
  FlagsContinuation cont;
  EmitInt32MulWithOverflow(this, node, &cont);
}

void InstructionSelector::VisitInt64AddWithOverflow(OpIndex node) {
  OptionalOpIndex ovf = FindProjection(node, 1);
  if (ovf.valid()) {
    FlagsContinuation cont = FlagsContinuation::ForSet(kOverflow, ovf.value());
    return VisitBinop(this, node, RegisterRepresentation::Word64(), kArm64Add,
                      kArithmeticImm, &cont);
  }
  FlagsContinuation cont;
  VisitBinop(this, node, RegisterRepresentation::Word64(), kArm64Add,
             kArithmeticImm, &cont);
}

void InstructionSelector::VisitInt64SubWithOverflow(OpIndex node) {
  OptionalOpIndex ovf = FindProjection(node, 1);
  if (ovf.valid()) {
    FlagsContinuation cont = FlagsContinuation::ForSet(kOverflow, ovf.value());
    return VisitBinop(this, node, RegisterRepresentation::Word64(), kArm64Sub,
                      kArithmeticImm, &cont);
  }
  FlagsContinuation cont;
  VisitBinop(this, node, RegisterRepresentation::Word64(), kArm64Sub,
             kArithmeticImm, &cont);
}

void InstructionSelector::VisitInt64MulWithOverflow(OpIndex node) {
  OptionalOpIndex ovf = FindProjection(node, 1);
  if (ovf.valid()) {
    // ARM64 doesn't set the overflow flag for multiplication, so we need to
    // test on kNotEqual. Here is the code sequence used:
    //   mul result, left, right
    //   smulh high, left, right
    //   cmp high, result, asr 63
    FlagsContinuation cont = FlagsContinuation::ForSet(kNotEqual, ovf.value());
    return EmitInt64MulWithOverflow(this, node, &cont);
  }
  FlagsContinuation cont;
  EmitInt64MulWithOverflow(this, node, &cont);
}

void InstructionSelector::VisitInt64LessThan(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kSignedLessThan, node);
  VisitWordCompare(this, node, kArm64Cmp, &cont, kArithmeticImm);
}

void InstructionSelector::VisitInt64LessThanOrEqual(OpIndex node) {
  FlagsContinuation cont =
      FlagsContinuation::ForSet(kSignedLessThanOrEqual, node);
  VisitWordCompare(this, node, kArm64Cmp, &cont, kArithmeticImm);
}

void InstructionSelector::VisitUint64LessThan(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kUnsignedLessThan, node);
  VisitWordCompare(this, node, kArm64Cmp, &cont, kArithmeticImm);
}

void InstructionSelector::VisitUint64LessThanOrEqual(OpIndex node) {
  FlagsContinuation cont =
      FlagsContinuation::ForSet(kUnsignedLessThanOrEqual, node);
  VisitWordCompare(this, node, kArm64Cmp, &cont, kArithmeticImm);
}

void InstructionSelector::VisitFloat32Neg(OpIndex node) {
  Arm64OperandGenerator g(this);
  OpIndex input = this->Get(node).input(0);
  const Operation& input_op = this->Get(input);
  if (input_op.Is<Opmask::kFloat32Mul>() && CanCover(node, input)) {
    const FloatBinopOp& mul = input_op.Cast<FloatBinopOp>();
    Emit(kArm64Float32Fnmul, g.DefineAsRegister(node),
         g.UseRegister(mul.left()), g.UseRegister(mul.right()));
    return;
  }
  VisitRR(this, kArm64Float32Neg, node);
}

void InstructionSelector::VisitFloat32Mul(OpIndex node) {
  Arm64OperandGenerator g(this);
  const FloatBinopOp& mul = this->Get(node).template Cast<FloatBinopOp>();
  const Operation& lhs = this->Get(mul.left());

  if (!ensure_deterministic_nan_ && lhs.Is<Opmask::kFloat32Negate>() &&
      CanCover(node, mul.left())) {
    Emit(kArm64Float32Fnmul, g.DefineAsRegister(node),
         g.UseRegister(lhs.input(0)), g.UseRegister(mul.right()));
    return;
  }

  const Operation& rhs = this->Get(mul.right());
  if (!ensure_deterministic_nan_ && rhs.Is<Opmask::kFloat32Negate>() &&
      CanCover(node, mul.right())) {
    Emit(kArm64Float32Fnmul, g.DefineAsRegister(node),
         g.UseRegister(rhs.input(0)), g.UseRegister(mul.left()));
    return;
  }
  return VisitRRR(this, kArm64Float32Mul, node);
}

void InstructionSelector::VisitFloat32Abs(OpIndex node) {
  Arm64OperandGenerator g(this);
  OpIndex in = Cast<FloatUnaryOp>(node).input();
  const Operation& input_op = Get(in);
  if (input_op.Is<Opmask::kFloat32Sub>() && CanCover(node, in)) {
    const FloatBinopOp& sub = input_op.Cast<FloatBinopOp>();
    Emit(kArm64Float32Abd, g.DefineAsRegister(node), g.UseRegister(sub.left()),
         g.UseRegister(sub.right()));
    return;
  }

  return VisitRR(this, kArm64Float32Abs, node);
}

void InstructionSelector::VisitFloat64Abs(OpIndex node) {
  Arm64OperandGenerator g(this);
  OpIndex in = Cast<FloatUnaryOp>(node).input();
  const Operation& input_op = this->Get(in);
  if (input_op.Is<Opmask::kFloat64Sub>() && CanCover(node, in)) {
    const FloatBinopOp& sub = input_op.Cast<FloatBinopOp>();
    Emit(kArm64Float64Abd, g.DefineAsRegister(node), g.UseRegister(sub.left()),
         g.UseRegister(sub.right()));
    return;
  }

  return VisitRR(this, kArm64Float64Abs, node);
}

void InstructionSelector::VisitFloat32Equal(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kEqual, node);
  VisitFloat32Compare(this, node, &cont);
}

void InstructionSelector::VisitFloat32LessThan(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kFloatLessThan, node);
  VisitFloat32Compare(this, node, &cont);
}

void InstructionSelector::VisitFloat32LessThanOrEqual(OpIndex node) {
  FlagsContinuation cont =
      FlagsContinuation::ForSet(kFloatLessThanOrEqual, node);
  VisitFloat32Compare(this, node, &cont);
}

void InstructionSelector::VisitFloat64Equal(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kEqual, node);
  VisitFloat64Compare(this, node, &cont);
}

void InstructionSelector::VisitFloat64LessThan(OpIndex node) {
  FlagsContinuation cont = FlagsContinuation::ForSet(kFloatLessThan, node);
  VisitFloat64Compare(this, node, &cont);
}

void InstructionSelector::VisitFloat64LessThanOrEqual(OpIndex node) {
  FlagsContinuation cont =
      FlagsContinuation::ForSet(kFloatLessThanOrEqual, node);
  VisitFloat64Compare(this, node, &cont);
}

void InstructionSelector::VisitBitcastWord32PairToFloat64(OpIndex node) {
  Arm64OperandGenerator g(this);
  const auto& bitcast = this->Cast<BitcastWord32PairToFloat64Op>(node);
  OpIndex hi = bitcast.high_word32();
  OpIndex lo = bitcast.low_word32();

  int vreg = g.AllocateVirtualRegister();
  Emit(kArm64Bfi, g.DefineSameAsFirstForVreg(vreg), g.UseRegister(lo),
       g.UseRegister(hi), g.TempImmediate(32), g.TempImmediate(32));
  Emit(kArm64Float64MoveU64, g.DefineAsRegister(node),
       g.UseRegisterForVreg(vreg));
}

void InstructionSelector::VisitFloat64InsertLowWord32(OpIndex node) {
  UNIMPLEMENTED();
}

void InstructionSelector::VisitFloat64InsertHighWord32(OpIndex node) {
  UNIMPLEMENTED();
}

void InstructionSelector::VisitFloat64Neg(OpIndex node) {
  Arm64OperandGenerator g(this);
  OpIndex input = this->Get(node).input(0);
  const Operation& input_op = this->Get(input);
  if (input_op.Is<Opmask::kFloat64Mul>() && CanCover(node, input)) {
    const FloatBinopOp& mul = input_op.Cast<FloatBinopOp>();
    Emit(kArm64Float64Fnmul, g.DefineAsRegister(node),
         g.UseRegister(mul.left()), g.UseRegister(mul.right()));
    return;
  }
  VisitRR(this, kArm64Float64Neg, node);
}

void InstructionSelector::VisitFloat64Mul(OpIndex node) {
  Arm64OperandGenerator g(this);
  const FloatBinopOp& mul = this->Get(node).template Cast<FloatBinopOp>();
  const Operation& lhs = this->Get(mul.left());
  if (lhs.Is<Opmask::kFloat64Negate>() && CanCover(node, mul.left())) {
    Emit(kArm64Float64Fnmul, g.DefineAsRegister(node),
         g.UseRegister(lhs.input(0)), g.UseRegister(mul.right()));
    return;
  }

  const Operation& rhs = this->Get(mul.right());
  if (rhs.Is<Opmask::kFloat64Negate>() && CanCover(node, mul.right())) {
    Emit(kArm64Float64Fnmul, g.DefineAsRegister(node),
         g.UseRegister(rhs.input(0)), g.UseRegister(mul.left()));
    return;
  }
  return VisitRRR(this, kArm64Float64Mul, node);
}

void InstructionSelector::VisitMemoryBarrier(OpIndex node) {
  // Use DMB ISH for both acquire-release and sequentially consistent barriers.
  Arm64OperandGenerator g(this);
  Emit(kArm64DmbIsh, g.NoOutput());
}

void InstructionSelector::VisitWord32AtomicLoad(OpIndex node) {
  VisitAtomicLoad(this, node, AtomicWidth::kWord32);
}

void InstructionSelector::VisitWord64AtomicLoad(OpIndex node) {
  VisitAtomicLoad(this, node, AtomicWidth::kWord64);
}

void InstructionSelector::VisitWord32AtomicStore(OpIndex node) {
  VisitAtomicStore(this, node, AtomicWidth::kWord32);
}

void InstructionSelector::VisitWord64AtomicStore(OpIndex node) {
  VisitAtomicStore(this, node, AtomicWidth::kWord64);
}

void InstructionSelector::VisitWord32AtomicExchange(OpIndex node) {
  const AtomicRMWOp& atomic_op = this->Get(node).template Cast<AtomicRMWOp>();
  ArchOpcode opcode;
  if (atomic_op.memory_rep == MemoryRepresentation::Int8()) {
    opcode = kAtomicExchangeInt8;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint8()) {
    opcode = kAtomicExchangeUint8;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Int16()) {
    opcode = kAtomicExchangeInt16;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint16()) {
    opcode = kAtomicExchangeUint16;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Int32() ||
             atomic_op.memory_rep == MemoryRepresentation::Uint32()) {
    opcode = kAtomicExchangeWord32;
  } else {
    UNREACHABLE();
  }
  VisitAtomicExchange(this, node, opcode, AtomicWidth::kWord32,
                      atomic_op.memory_access_kind);
}

void InstructionSelector::VisitWord64AtomicExchange(OpIndex node) {
  const AtomicRMWOp& atomic_op = this->Get(node).template Cast<AtomicRMWOp>();
  ArchOpcode opcode;
  if (atomic_op.memory_rep == MemoryRepresentation::Uint8()) {
    opcode = kAtomicExchangeUint8;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint16()) {
    opcode = kAtomicExchangeUint16;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint32()) {
    opcode = kAtomicExchangeWord32;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint64()) {
    opcode = kArm64Word64AtomicExchangeUint64;
  } else {
    UNREACHABLE();
  }
  VisitAtomicExchange(this, node, opcode, AtomicWidth::kWord64,
                      atomic_op.memory_access_kind);
}

void InstructionSelector::VisitTaggedAtomicExchange(OpIndex node) {
  const AtomicRMWOp& atomic_op = Cast<AtomicRMWOp>(node);
  AtomicWidth width =
      COMPRESS_POINTERS_BOOL ? AtomicWidth::kWord32 : AtomicWidth::kWord64;
  VisitAtomicExchange(this, node, kAtomicExchangeWithWriteBarrier, width,
                      atomic_op.memory_access_kind);
}

void InstructionSelector::VisitWord32AtomicCompareExchange(OpIndex node) {
  const AtomicRMWOp& atomic_op = this->Get(node).template Cast<AtomicRMWOp>();
  ArchOpcode opcode;
  if (atomic_op.memory_rep == MemoryRepresentation::Int8()) {
    opcode = kAtomicCompareExchangeInt8;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint8()) {
    opcode = kAtomicCompareExchangeUint8;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Int16()) {
    opcode = kAtomicCompareExchangeInt16;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint16()) {
    opcode = kAtomicCompareExchangeUint16;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Int32() ||
             atomic_op.memory_rep == MemoryRepresentation::Uint32()) {
    opcode = kAtomicCompareExchangeWord32;
  } else {
    UNREACHABLE();
  }
  VisitAtomicCompareExchange(this, node, opcode, AtomicWidth::kWord32,
                             atomic_op.memory_access_kind);
}

void InstructionSelector::VisitWord64AtomicCompareExchange(OpIndex node) {
  const AtomicRMWOp& atomic_op = this->Get(node).template Cast<AtomicRMWOp>();
  ArchOpcode opcode;
  if (atomic_op.memory_rep == MemoryRepresentation::Uint8()) {
    opcode = kAtomicCompareExchangeUint8;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint16()) {
    opcode = kAtomicCompareExchangeUint16;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint32()) {
    opcode = kAtomicCompareExchangeWord32;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint64()) {
    opcode = kArm64Word64AtomicCompareExchangeUint64;
  } else {
    UNREACHABLE();
  }
  VisitAtomicCompareExchange(this, node, opcode, AtomicWidth::kWord64,
                             atomic_op.memory_access_kind);
}

void InstructionSelector::VisitTaggedAtomicCompareExchange(OpIndex node) {
  const AtomicRMWOp& atomic_op = Cast<AtomicRMWOp>(node);
  AtomicWidth width =
      COMPRESS_POINTERS_BOOL ? AtomicWidth::kWord32 : AtomicWidth::kWord64;
  VisitAtomicCompareExchange(this, node, kAtomicCompareExchangeWithWriteBarrier,
                             width, atomic_op.memory_access_kind);
}

void InstructionSelector::VisitWord32AtomicBinaryOperation(
    OpIndex node, ArchOpcode int8_op, ArchOpcode uint8_op, ArchOpcode int16_op,
    ArchOpcode uint16_op, ArchOpcode word32_op) {
  const AtomicRMWOp& atomic_op = this->Get(node).template Cast<AtomicRMWOp>();
  ArchOpcode opcode;
  if (atomic_op.memory_rep == MemoryRepresentation::Int8()) {
    opcode = int8_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint8()) {
    opcode = uint8_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Int16()) {
    opcode = int16_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint16()) {
    opcode = uint16_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Int32() ||
             atomic_op.memory_rep == MemoryRepresentation::Uint32()) {
    opcode = word32_op;
  } else {
    UNREACHABLE();
  }
  VisitAtomicBinop(this, node, opcode, AtomicWidth::kWord32,
                   atomic_op.memory_access_kind);
}

#define VISIT_ATOMIC_BINOP(op)                                           \
  void InstructionSelector::VisitWord32Atomic##op(OpIndex node) {        \
    VisitWord32AtomicBinaryOperation(                                    \
        node, kAtomic##op##Int8, kAtomic##op##Uint8, kAtomic##op##Int16, \
        kAtomic##op##Uint16, kAtomic##op##Word32);                       \
  }
VISIT_ATOMIC_BINOP(Add)
VISIT_ATOMIC_BINOP(Sub)
VISIT_ATOMIC_BINOP(And)
VISIT_ATOMIC_BINOP(Or)
VISIT_ATOMIC_BINOP(Xor)
#undef VISIT_ATOMIC_BINOP

void InstructionSelector::VisitWord64AtomicBinaryOperation(
    OpIndex node, ArchOpcode uint8_op, ArchOpcode uint16_op,
    ArchOpcode uint32_op, ArchOpcode uint64_op) {
  const AtomicRMWOp& atomic_op = this->Get(node).template Cast<AtomicRMWOp>();
  ArchOpcode opcode;
  if (atomic_op.memory_rep == MemoryRepresentation::Uint8()) {
    opcode = uint8_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint16()) {
    opcode = uint16_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint32()) {
    opcode = uint32_op;
  } else if (atomic_op.memory_rep == MemoryRepresentation::Uint64()) {
    opcode = uint64_op;
  } else {
    UNREACHABLE();
  }
  VisitAtomicBinop(this, node, opcode, AtomicWidth::kWord64,
                   atomic_op.memory_access_kind);
}

#define VISIT_ATOMIC_BINOP(op)                                                 \
  void InstructionSelector::VisitWord64Atomic##op(OpIndex node) {              \
    VisitWord64AtomicBinaryOperation(node, kAtomic##op##Uint8,                 \
                                     kAtomic##op##Uint16, kAtomic##op##Word32, \
                                     kArm64Word64Atomic##op##Uint64);          \
  }
VISIT_ATOMIC_BINOP(Add)
VISIT_ATOMIC_BINOP(Sub)
VISIT_ATOMIC_BINOP(And)
VISIT_ATOMIC_BINOP(Or)
VISIT_ATOMIC_BINOP(Xor)
#undef VISIT_ATOMIC_BINOP

void InstructionSelector::VisitInt32AbsWithOverflow(OpIndex node) {
  UNREACHABLE();
}

void InstructionSelector::VisitInt64AbsWithOverflow(OpIndex node) {
  UNREACHABLE();
}

#if V8_ENABLE_SIMD128
#define SIMD_UNOP_LIST(V)                                       \
  V(F64x2ConvertLowI32x4S, kArm64F64x2ConvertLowI32x4S)         \
  V(F64x2ConvertLowI32x4U, kArm64F64x2ConvertLowI32x4U)         \
  V(F64x2PromoteLowF32x4, kArm64F64x2PromoteLowF32x4)           \
  V(F32x4SConvertI32x4, kArm64F32x4SConvertI32x4)               \
  V(F32x4UConvertI32x4, kArm64F32x4UConvertI32x4)               \
  V(F32x4DemoteF64x2Zero, kArm64F32x4DemoteF64x2Zero)           \
  V(F16x8SConvertI16x8, kArm64F16x8SConvertI16x8)               \
  V(F16x8UConvertI16x8, kArm64F16x8UConvertI16x8)               \
  V(I16x8SConvertF16x8, kArm64I16x8SConvertF16x8)               \
  V(I16x8UConvertF16x8, kArm64I16x8UConvertF16x8)               \
  V(F16x8DemoteF32x4Zero, kArm64F16x8DemoteF32x4Zero)           \
  V(F16x8DemoteF64x2Zero, kArm64F16x8DemoteF64x2Zero)           \
  V(F32x4PromoteLowF16x8, kArm64F32x4PromoteLowF16x8)           \
  V(I64x2BitMask, kArm64I64x2BitMask)                           \
  V(I32x4SConvertF32x4, kArm64I32x4SConvertF32x4)               \
  V(I32x4UConvertF32x4, kArm64I32x4UConvertF32x4)               \
  V(I32x4RelaxedTruncF32x4S, kArm64I32x4SConvertF32x4)          \
  V(I32x4RelaxedTruncF32x4U, kArm64I32x4UConvertF32x4)          \
  V(I32x4BitMask, kArm64I32x4BitMask)                           \
  V(I32x4TruncSatF64x2SZero, kArm64I32x4TruncSatF64x2SZero)     \
  V(I32x4TruncSatF64x2UZero, kArm64I32x4TruncSatF64x2UZero)     \
  V(I32x4RelaxedTruncF64x2SZero, kArm64I32x4TruncSatF64x2SZero) \
  V(I32x4RelaxedTruncF64x2UZero, kArm64I32x4TruncSatF64x2UZero) \
  V(I16x8BitMask, kArm64I16x8BitMask)                           \
  V(S128Not, kArm64S128Not)                                     \
  V(V128AnyTrue, kArm64V128AnyTrue)

#define SIMD_UNOP_LANE_SIZE_LIST(V)           \
  V(F64x2Splat, kArm64FSplat, LaneSize::kL64) \
  V(F64x2Abs, kArm64FAbs, LaneSize::kL64)     \
  V(F64x2Sqrt, kArm64FSqrt, LaneSize::kL64)   \
  V(F64x2Neg, kArm64FNeg, LaneSize::kL64)     \
  V(F32x4Splat, kArm64FSplat, LaneSize::kL32) \
  V(F32x4Abs, kArm64FAbs, LaneSize::kL32)     \
  V(F32x4Sqrt, kArm64FSqrt, LaneSize::kL32)   \
  V(F32x4Neg, kArm64FNeg, LaneSize::kL32)     \
  V(I64x2Splat, kArm64ISplat, LaneSize::kL64) \
  V(I64x2Abs, kArm64IAbs, LaneSize::kL64)     \
  V(I64x2Neg, kArm64INeg, LaneSize::kL64)     \
  V(I32x4Splat, kArm64ISplat, LaneSize::kL32) \
  V(I32x4Abs, kArm64IAbs, LaneSize::kL32)     \
  V(I32x4Neg, kArm64INeg, LaneSize::kL32)     \
  V(F16x8Splat, kArm64FSplat, LaneSize::kL16) \
  V(F16x8Abs, kArm64FAbs, LaneSize::kL16)     \
  V(F16x8Sqrt, kArm64FSqrt, LaneSize::kL16)   \
  V(F16x8Neg, kArm64FNeg, LaneSize::kL16)     \
  V(I16x8Splat, kArm64ISplat, LaneSize::kL16) \
  V(I16x8Abs, kArm64IAbs, LaneSize::kL16)     \
  V(I16x8Neg, kArm64INeg, LaneSize::kL16)     \
  V(I8x16Splat, kArm64ISplat, LaneSize::kL8)  \
  V(I8x16Abs, kArm64IAbs, LaneSize::kL8)      \
  V(I8x16Neg, kArm64INeg, LaneSize::kL8)

#define SIMD_ISHL_OP_LIST(V)  \
  V(I64x2Shl, LaneSize::kL64) \
  V(I32x4Shl, LaneSize::kL32) \
  V(I16x8Shl, LaneSize::kL16) \
  V(I8x16Shl, LaneSize::kL8)

#define SIMD_ISHRS_OP_LIST(V)  \
  V(I64x2ShrS, LaneSize::kL64) \
  V(I32x4ShrS, LaneSize::kL32) \
  V(I16x8ShrS, LaneSize::kL16) \
  V(I8x16ShrS, LaneSize::kL8)

#define SIMD_ISHRU_OP_LIST(V)  \
  V(I64x2ShrU, LaneSize::kL64) \
  V(I32x4ShrU, LaneSize::kL32) \
  V(I16x8ShrU, LaneSize::kL16) \
  V(I8x16ShrU, LaneSize::kL8)

#define SIMD_BINOP_LIST(V)                                        \
  V(I32x4Mul, kArm64IMul | LaneSizeField::encode(LaneSize::kL32)) \
  V(I16x8Mul, kArm64IMul | LaneSizeField::encode(LaneSize::kL16)) \
  V(I16x8Q15MulRSatS, kArm64I16x8Q15MulRSatS)                     \
  V(I16x8RelaxedQ15MulRS, kArm64I16x8Q15MulRSatS)

#define SIMD_BINOP_LANE_SIZE_LIST(V)                               \
  V(F64x2Min, kArm64FMin, LaneSize::kL64)                          \
  V(F64x2Max, kArm64FMax, LaneSize::kL64)                          \
  V(F64x2Add, kArm64FAdd, LaneSize::kL64)                          \
  V(F64x2Sub, kArm64FSub, LaneSize::kL64)                          \
  V(F64x2Div, kArm64FDiv, LaneSize::kL64)                          \
  V(F64x2RelaxedMin, kArm64FMin, LaneSize::kL64)                   \
  V(F64x2RelaxedMax, kArm64FMax, LaneSize::kL64)                   \
  V(F32x4Min, kArm64FMin, LaneSize::kL32)                          \
  V(F32x4Max, kArm64FMax, LaneSize::kL32)                          \
  V(F32x4Add, kArm64FAdd, LaneSize::kL32)                          \
  V(F32x4Sub, kArm64FSub, LaneSize::kL32)                          \
  V(F32x4Div, kArm64FDiv, LaneSize::kL32)                          \
  V(F32x4RelaxedMin, kArm64FMin, LaneSize::kL32)                   \
  V(F32x4RelaxedMax, kArm64FMax, LaneSize::kL32)                   \
  V(F16x8Add, kArm64FAdd, LaneSize::kL16)                          \
  V(F16x8Sub, kArm64FSub, LaneSize::kL16)                          \
  V(F16x8Mul, kArm64FMul, LaneSize::kL16)                          \
  V(F16x8Div, kArm64FDiv, LaneSize::kL16)                          \
  V(F16x8Min, kArm64FMin, LaneSize::kL16)                          \
  V(F16x8Max, kArm64FMax, LaneSize::kL16)                          \
  V(I32x4GtU, kArm64IGtU, LaneSize::kL32)                          \
  V(I32x4GeU, kArm64IGeU, LaneSize::kL32)                          \
  V(I32x4MinS, kArm64IMinS, LaneSize::kL32)                        \
  V(I32x4MaxS, kArm64IMaxS, LaneSize::kL32)                        \
  V(I32x4MinU, kArm64IMinU, LaneSize::kL32)                        \
  V(I32x4MaxU, kArm64IMaxU, LaneSize::kL32)                        \
  V(I16x8AddSatS, kArm64IAddSatS, LaneSize::kL16)                  \
  V(I16x8SubSatS, kArm64ISubSatS, LaneSize::kL16)                  \
  V(I16x8AddSatU, kArm64IAddSatU, LaneSize::kL16)                  \
  V(I16x8SubSatU, kArm64ISubSatU, LaneSize::kL16)                  \
  V(I16x8GtU, kArm64IGtU, LaneSize::kL16)                          \
  V(I16x8GeU, kArm64IGeU, LaneSize::kL16)                          \
  V(I16x8RoundingAverageU, kArm64RoundingAverageU, LaneSize::kL16) \
  V(I8x16RoundingAverageU, kArm64RoundingAverageU, LaneSize::kL8)  \
  V(I16x8MinS, kArm64IMinS, LaneSize::kL16)                        \
  V(I16x8MaxS, kArm64IMaxS, LaneSize::kL16)                        \
  V(I16x8MinU, kArm64IMinU, LaneSize::kL16)                        \
  V(I16x8MaxU, kArm64IMaxU, LaneSize::kL16)                        \
  V(I8x16Sub, kArm64ISub, LaneSize::kL8)                           \
  V(I8x16AddSatS, kArm64IAddSatS, LaneSize::kL8)                   \
  V(I8x16SubSatS, kArm64ISubSatS, LaneSize::kL8)                   \
  V(I8x16AddSatU, kArm64IAddSatU, LaneSize::kL8)                   \
  V(I8x16SubSatU, kArm64ISubSatU, LaneSize::kL8)                   \
  V(I8x16GtU, kArm64IGtU, LaneSize::kL8)                           \
  V(I8x16GeU, kArm64IGeU, LaneSize::kL8)                           \
  V(I8x16MinS, kArm64IMinS, LaneSize::kL8)                         \
  V(I8x16MaxS, kArm64IMaxS, LaneSize::kL8)                         \
  V(I8x16MinU, kArm64IMinU, LaneSize::kL8)                         \
  V(I8x16MaxU, kArm64IMaxU, LaneSize::kL8)

#define SIMD_VISIT_ALLTRUE(Name, lane_size)                                \
  void InstructionSelector::Visit##Name(OpIndex node) {                    \
    VisitRR(this, kArm64AllTrue | LaneSizeField::encode(lane_size), node); \
  }

SIMD_VISIT_ALLTRUE(I64x2AllTrue, LaneSize::kL64)
SIMD_VISIT_ALLTRUE(I32x4AllTrue, LaneSize::kL32)
SIMD_VISIT_ALLTRUE(I16x8AllTrue, LaneSize::kL16)
SIMD_VISIT_ALLTRUE(I8x16AllTrue, LaneSize::kL8)
#undef SIMD_VISIT_ALLTRUE

void InstructionSelector::VisitS128Const(OpIndex node) {
  Arm64OperandGenerator g(this);
  static const int kUint32Immediates = 4;
  uint32_t val[kUint32Immediates];
  static_assert(sizeof(val) == kSimd128Size);
  const Simd128ConstantOp& constant =
      this->Get(node).template Cast<Simd128ConstantOp>();
  memcpy(val, constant.value.data(), kSimd128Size);
  Emit(kArm64S128Const, g.DefineAsRegister(node), g.UseImmediate(val[0]),
       g.UseImmediate(val[1]), g.UseImmediate(val[2]), g.UseImmediate(val[3]));
}

namespace {

struct BicImmParam {
  BicImmParam(uint32_t imm, uint8_t lane_size, uint8_t shift_amount)
      : imm(imm), lane_size(lane_size), shift_amount(shift_amount) {}
  uint8_t imm;
  uint8_t lane_size;
  uint8_t shift_amount;
};

struct BicImmResult {
  BicImmResult(std::optional<BicImmParam> param, OpIndex const_node,
               OpIndex other_node)
      : param(param), const_node(const_node), other_node(other_node) {}
  std::optional<BicImmParam> param;
  OpIndex const_node;
  OpIndex other_node;
};

std::optional<BicImmParam> BicImm16bitHelper(uint16_t val) {
  uint8_t byte0 = val & 0xFF;
  uint8_t byte1 = val >> 8;
  // Cannot use Bic if both bytes are not 0x00
  if (byte0 == 0x00) {
    return BicImmParam(byte1, 16, 8);
  }
  if (byte1 == 0x00) {
    return BicImmParam(byte0, 16, 0);
  }
  return std::nullopt;
}

std::optional<BicImmParam> BicImm32bitHelper(uint32_t val) {
  for (int i = 0; i < 4; i++) {
    // All bytes are 0 but one
    if ((val & (0xFF << (8 * i))) == val) {
      return BicImmParam(static_cast<uint8_t>(val >> i * 8), 32, i * 8);
    }
  }
  // Low and high 2 bytes are equal
  if ((val >> 16) == (0xFFFF & val)) {
    return BicImm16bitHelper(0xFFFF & val);
  }
  return std::nullopt;
}

std::optional<BicImmParam> BicImmConstHelper(const Operation& op,
                                             bool not_imm) {
  const int kUint32Immediates = 4;
  uint32_t val[kUint32Immediates];
  static_assert(sizeof(val) == kSimd128Size);
  memcpy(val, op.Cast<Simd128ConstantOp>().value.data(), kSimd128Size);
  // If 4 uint32s are not the same, cannot emit Bic
  if (!(val[0] == val[1] && val[1] == val[2] && val[2] == val[3])) {
    return std::nullopt;
  }
  return BicImm32bitHelper(not_imm ? ~val[0] : val[0]);
}

std::optional<BicImmResult> BicImmHelper(InstructionSelector* selector,
                                         OpIndex and_node, bool not_imm) {
  const Simd128BinopOp& op = selector->Get(and_node).Cast<Simd128BinopOp>();
  // If we are negating the immediate then we are producing And(x, imm), and so
  // can take the immediate from the left or right input. Otherwise we are
  // producing And(x, Not(imm)), which can only be used when the immediate is
  // the right (negated) input.
  if (not_imm && selector->Get(op.left()).Is<Simd128ConstantOp>()) {
    return BicImmResult(BicImmConstHelper(selector->Get(op.left()), not_imm),
                        op.left(), op.right());
  }
  if (selector->Get(op.right()).Is<Simd128ConstantOp>()) {
    return BicImmResult(BicImmConstHelper(selector->Get(op.right()), not_imm),
                        op.right(), op.left());
  }
  return std::nullopt;
}

bool TryEmitS128AndNotImm(InstructionSelector* selector, OpIndex node,
                          bool not_imm) {
  Arm64OperandGenerator g(selector);
  std::optional<BicImmResult> result = BicImmHelper(selector, node, not_imm);
  if (!result.has_value()) return false;
  std::optional<BicImmParam> param = result->param;
  if (param.has_value()) {
    if (selector->CanCover(node, result->other_node)) {
      selector->Emit(
          kArm64S128AndNot |
              LaneSizeField::encode(LaneSizeFromBits(param->lane_size)),
          g.DefineSameAsFirst(node), g.UseRegister(result->other_node),
          g.UseImmediate(param->imm), g.UseImmediate(param->shift_amount));
      return true;
    }
  }
  return false;
}

}  // namespace

void InstructionSelector::VisitS128AndNot(OpIndex node) {
  if (!TryEmitS128AndNotImm(this, node, false)) {
    VisitRRR(this, kArm64S128AndNot, node);
  }
}

void InstructionSelector::VisitS128And(OpIndex node) {
  // AndNot can be used if we negate the immediate input of And.
  if (!TryEmitS128AndNotImm(this, node, true)) {
    VisitRRR(this, kArm64S128And, node);
  }
}

namespace {

bool TryEmitS128OrNot(InstructionSelector* selector, OpIndex node) {
  Arm64OperandGenerator g(selector);

  const Simd128BinopOp& or_op = selector->Get(node).Cast<Simd128BinopOp>();

  // If the RHS is unary, check if it's a NOT op.
  if (const Simd128UnaryOp* rhs =
          selector->TryCast<Opmask::kSimd128S128Not>(or_op.right())) {
    if (selector->CanCover(node, or_op.right())) {  // (LHS OR (NOT RHS)) found.
      selector->Emit(kArm64S128OrNot, g.DefineAsRegister(node),
                     g.UseRegister(or_op.left()), g.UseRegister(rhs->input()));
      return true;
    }
  }

  // If the LHS is unary, check if it's a NOT op.
  if (const Simd128UnaryOp* lhs =
          selector->TryCast<Opmask::kSimd128S128Not>(or_op.left())) {
    if (selector->CanCover(node, or_op.left())) {  // ((NOT LHS) OR RHS) found.
      selector->Emit(kArm64S128OrNot, g.DefineAsRegister(node),
                     g.UseRegister(or_op.right()), g.UseRegister(lhs->input()));
      return true;
    }
  }

  // Else: Emit regular OR instruction.
  return false;
}

bool TryEmitS128Xar(InstructionSelector* selector, OpIndex node) {
  if (!CpuFeatures::IsSupported(SHA3)) {
    return false;
  }
  // Search for the pattern:
  // x = xor (a, b)
  // or (shl (x, c0), ushr(x, c1))
  // Where c0 + c1 == 64, and so results in the or performing a rotation.

  const Simd128BinopOp& or_op = selector->Get(node).Cast<Simd128BinopOp>();

  if (!selector->CanCover(node, or_op.left()) ||
      !selector->CanCover(node, or_op.right())) {
    return false;
  }

  const Simd128ShiftOp* shl_op =
      selector->TryCast<Opmask::kSimd128I64x2Shl>(or_op.left());
  const Simd128ShiftOp* shru_op =
      selector->TryCast<Opmask::kSimd128I64x2ShrU>(or_op.right());
  if (!shl_op && !shru_op) {
    shl_op = selector->TryCast<Opmask::kSimd128I64x2Shl>(or_op.right());
    shru_op = selector->TryCast<Opmask::kSimd128I64x2ShrU>(or_op.left());
  }
  if (!shru_op || !shl_op) {
    return false;
  }

  uint32_t shl_const = 0;
  uint32_t shru_const = 0;
  if (!selector->MatchIntegralWord32Constant(shl_op->shift(), &shl_const) ||
      !selector->MatchIntegralWord32Constant(shru_op->shift(), &shru_const)) {
    return false;
  }
  // Ensure the constants create a 64-bit rotate.
  if (shl_const + shru_const != 64 || shl_op->input() != shru_op->input()) {
    return false;
  }

  Arm64OperandGenerator g(selector);
  if (const Simd128BinopOp* xor_op =
          selector->TryCast<Opmask::kSimd128Xor>(shl_op->input())) {
    if (xor_op->saturated_use_count.Is(2) &&
        selector->InCurrentBlock(shl_op->input())) {
      selector->Emit(
          kArm64Xar, g.DefineAsRegister(node), g.UseRegister(xor_op->left()),
          g.UseRegister(xor_op->right()), g.UseImmediate(shru_const));
      return true;
    }
  }
  // If we don't find an xor, pass a zero so we perform a rotate and no xor.
  selector->Emit(kArm64Xar, g.DefineAsRegister(node),
                 g.UseRegister(shl_op->input()), g.TempImmediate(0),
                 g.UseImmediate(shru_const));
  return true;
}

}  // namespace

void InstructionSelector::VisitS128Or(OpIndex node) {
  if (TryEmitS128OrNot(this, node)) {
    return;
  }
  if (TryEmitS128Xar(this, node)) {
    return;
  }
  VisitRRR(this, kArm64S128Or, node);
}

void InstructionSelector::VisitS128Zero(OpIndex node) {
  Arm64OperandGenerator g(this);
  Emit(kArm64S128Const, g.DefineAsRegister(node), g.UseImmediate(0),
       g.UseImmediate(0), g.UseImmediate(0), g.UseImmediate(0));
}

void InstructionSelector::VisitI32x4DotI8x16I7x16AddS(OpIndex node) {
  Arm64OperandGenerator g(this);
  const Simd128TernaryOp& op = Cast<Simd128TernaryOp>(node);
  InstructionOperand left = g.UseRegister(op.first());
  InstructionOperand right = g.UseRegister(op.second());
  InstructionOperand acc = g.UseRegister(op.third());

  if (CpuFeatures::IsSupported(DOTPROD)) {
    Emit(kArm64I32x4DotI8x16AddS, g.DefineSameAsInput(node, 2), left, right,
         acc);
  } else {
    InstructionOperand smull = g.TempSimd128Register();
    InstructionOperand smull2 = g.TempSimd128Register();
    InstructionOperand addp = g.TempSimd128Register();
    Emit(kArm64Smull | LaneSizeField::encode(LaneSize::kL16), smull, left,
         right);
    Emit(kArm64Smull2 | LaneSizeField::encode(LaneSize::kL16), smull2, left,
         right);
    Emit(kArm64IAddp | LaneSizeField::encode(LaneSize::kL16), addp, smull,
         smull2);
    Emit(kArm64Sadalp | LaneSizeField::encode(LaneSize::kL32),
         g.DefineSameAsFirst(node), acc, addp);
  }
}

void VisitI32x4DotI8x16(InstructionSelector* selector, OpIndex node,
                        ArchOpcode opcode) {
  DCHECK(CpuFeatures::IsSupported(DOTPROD));
  Arm64OperandGenerator g(selector);
  const Simd128BinopOp& op = selector->Cast<Simd128BinopOp>(node);
  InstructionOperand left = g.UseUniqueRegister(op.left());
  InstructionOperand right = g.UseUniqueRegister(op.right());
  InstructionOperand acc = g.TempSimd128Register();
  selector->Emit(kArm64S128Const, acc, g.UseImmediate(0), g.UseImmediate(0),
                 g.UseImmediate(0), g.UseImmediate(0));
  selector->Emit(opcode, g.DefineSameAsInput(node, 2), left, right, acc);
}

void InstructionSelector::VisitI32x4DotI8x16S(OpIndex node) {
  VisitI32x4DotI8x16(this, node, kArm64I32x4DotI8x16AddS);
}

void InstructionSelector::VisitI32x4DotI8x16U(OpIndex node) {
  VisitI32x4DotI8x16(this, node, kArm64I32x4DotI8x16AddU);
}

void VisitDot(InstructionSelector* selector, OpIndex node, int lane_size) {
  Arm64OperandGenerator g(selector);
  const Simd128BinopOp& op = selector->Cast<Simd128BinopOp>(node);
  InstructionOperand left = g.UseRegister(op.left());
  InstructionOperand right = g.UseRegister(op.right());

  InstructionOperand smull = g.TempSimd128Register();
  InstructionOperand smull2 = g.TempSimd128Register();
  selector->Emit(
      kArm64Smull | LaneSizeField::encode(LaneSizeFromBits(lane_size)), smull,
      left, right);
  selector->Emit(
      kArm64Smull2 | LaneSizeField::encode(LaneSizeFromBits(lane_size)), smull2,
      left, right);
  selector->Emit(
      kArm64IAddp | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
      g.DefineAsRegister(node), smull, smull2);
}

void InstructionSelector::VisitI16x8DotI8x16I7x16S(OpIndex node) {
  VisitDot(this, node, 16);
}

void InstructionSelector::VisitI32x4DotI16x8S(OpIndex node) {
  VisitDot(this, node, 32);
}

void InstructionSelector::VisitI8x16BitMask(OpIndex node) {
  Arm64OperandGenerator g(this);
  InstructionOperand temps[1];
  size_t temp_count = 0;

  if (CpuFeatures::IsSupported(PMULL1Q)) {
    temps[0] = g.TempSimd128Register();
    temp_count = 1;
  }

  const Simd128TestOp& op = Cast<Simd128TestOp>(node);
  Emit(kArm64I8x16BitMask, g.DefineAsRegister(node), g.UseRegister(op.input()),
       temp_count, temps);
}

#define SIMD_VISIT_EXTRACT_LANE(Type, T, Sign, LaneSize)                     \
  void InstructionSelector::Visit##Type##ExtractLane##Sign(OpIndex node) {   \
    VisitRRI(this,                                                           \
             kArm64##T##ExtractLane##Sign | LaneSizeField::encode(LaneSize), \
             node);                                                          \
  }
SIMD_VISIT_EXTRACT_LANE(F64x2, F, , LaneSize::kL64)
SIMD_VISIT_EXTRACT_LANE(F32x4, F, , LaneSize::kL32)
SIMD_VISIT_EXTRACT_LANE(F16x8, F, , LaneSize::kL16)
SIMD_VISIT_EXTRACT_LANE(I64x2, I, , LaneSize::kL64)
SIMD_VISIT_EXTRACT_LANE(I32x4, I, , LaneSize::kL32)
SIMD_VISIT_EXTRACT_LANE(I16x8, I, U, LaneSize::kL16)
SIMD_VISIT_EXTRACT_LANE(I16x8, I, S, LaneSize::kL16)
SIMD_VISIT_EXTRACT_LANE(I8x16, I, U, LaneSize::kL8)
SIMD_VISIT_EXTRACT_LANE(I8x16, I, S, LaneSize::kL8)
#undef SIMD_VISIT_EXTRACT_LANE

#define SIMD_VISIT_REPLACE_LANE(Type, T, LaneSize)                            \
  void InstructionSelector::Visit##Type##ReplaceLane(OpIndex node) {          \
    VisitRRIR(this, kArm64##T##ReplaceLane | LaneSizeField::encode(LaneSize), \
              node);                                                          \
  }
SIMD_VISIT_REPLACE_LANE(F64x2, F, LaneSize::kL64)
SIMD_VISIT_REPLACE_LANE(F32x4, F, LaneSize::kL32)
SIMD_VISIT_REPLACE_LANE(F16x8, F, LaneSize::kL16)
SIMD_VISIT_REPLACE_LANE(I64x2, I, LaneSize::kL64)
SIMD_VISIT_REPLACE_LANE(I32x4, I, LaneSize::kL32)
SIMD_VISIT_REPLACE_LANE(I16x8, I, LaneSize::kL16)
SIMD_VISIT_REPLACE_LANE(I8x16, I, LaneSize::kL8)
#undef SIMD_VISIT_REPLACE_LANE

#define SIMD_VISIT_MOVE_LANE(Type, LaneSize)                              \
  void InstructionSelector::Visit##Type##MoveLane(OpIndex node) {         \
    VisitRRII(this, kArm64S128MoveLane | LaneSizeField::encode(LaneSize), \
              node);                                                      \
  }
SIMD_VISIT_MOVE_LANE(I8x16, LaneSize::kL8)
SIMD_VISIT_MOVE_LANE(I16x8, LaneSize::kL16)
SIMD_VISIT_MOVE_LANE(I32x4, LaneSize::kL32)
SIMD_VISIT_MOVE_LANE(F32x4, LaneSize::kL32)
SIMD_VISIT_MOVE_LANE(I64x2, LaneSize::kL64)
SIMD_VISIT_MOVE_LANE(F64x2, LaneSize::kL64)
#undef SIMD_VISIT_MOVE_LANE

#define SIMD_VISIT_UNOP(Name, instruction)              \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitRR(this, instruction, node);                   \
  }
SIMD_UNOP_LIST(SIMD_VISIT_UNOP)
#undef SIMD_VISIT_UNOP
#undef SIMD_UNOP_LIST

#define SIMD_VISIT_ISHL_OP(Name, LaneSize)              \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitSimdShl(this, node, LaneSize);                 \
  }
SIMD_ISHL_OP_LIST(SIMD_VISIT_ISHL_OP)
#undef SIMD_VISIT_ISHL_OP
#undef SIMD_ISHL_OP_LIST

#define SIMD_VISIT_ISHRS_OP(Name, LaneSize)             \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitSimdShrS(this, node, LaneSize);                \
  }
SIMD_ISHRS_OP_LIST(SIMD_VISIT_ISHRS_OP)
#undef SIMD_VISIT_ISHRS_OP
#undef SIMD_ISHRS_OP_LIST

#define SIMD_VISIT_ISHRU_OP(Name, LaneSize)             \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitSimdShrU(this, node, LaneSize);                \
  }
SIMD_ISHRU_OP_LIST(SIMD_VISIT_ISHRU_OP)
#undef SIMD_VISIT_ISHRU_OP
#undef SIMD_ISHRU_OP_LIST

#define SIMD_VISIT_BINOP(Name, instruction)             \
  void InstructionSelector::Visit##Name(OpIndex node) { \
    VisitRRR(this, instruction, node);                  \
  }
SIMD_BINOP_LIST(SIMD_VISIT_BINOP)
#undef SIMD_VISIT_BINOP
#undef SIMD_BINOP_LIST

namespace {

struct AddSubHNMatch {
  OpIndex left;
  OpIndex right;
  LaneSize lane_size;
  InstructionCode low_opcode;
  InstructionCode high_opcode;
};

std::optional<AddSubHNMatch> TryMatchAddSubHN(InstructionSelector* selector,
                                              const Simd128ShiftOp& shift) {
  using ShiftKind = Simd128ShiftOp::Kind;
  using BinopKind = Simd128BinopOp::Kind;

  if (shift.kind == any_of(ShiftKind::kI16x8ShrS, ShiftKind::kI16x8ShrU,
                           ShiftKind::kI32x4ShrS, ShiftKind::kI32x4ShrU,
                           ShiftKind::kI64x2ShrS, ShiftKind::kI64x2ShrU)) {
    if (const auto* binop = selector->TryCast<Simd128BinopOp>(shift.input())) {
      const bool is_add =
          binop->kind == any_of(BinopKind::kI16x8Add, BinopKind::kI32x4Add,
                                BinopKind::kI64x2Add);
      const bool is_sub =
          binop->kind == any_of(BinopKind::kI16x8Sub, BinopKind::kI32x4Sub,
                                BinopKind::kI64x2Sub);

      if ((is_add || is_sub) &&
          binop->input_element_rep() == shift.input_element_rep()) {
        const int lane_bits = ElementSizeInBits(shift.input_element_rep());
        const int narrow_lane_bits = lane_bits / 2;

        int32_t amount;
        if (selector->MatchIntegralWord32Constant(shift.shift(), &amount) &&
            (amount & (lane_bits - 1)) == narrow_lane_bits) {
          const LaneSize lane_size = LaneSizeFromBits(lane_bits);
          const InstructionCode lane_size_field =
              LaneSizeField::encode(lane_size);

          return AddSubHNMatch{
              binop->left(), binop->right(), lane_size,
              (is_add ? kArm64Addhn : kArm64Subhn) | lane_size_field,
              (is_add ? kArm64Addhn2 : kArm64Subhn2) | lane_size_field};
        }
      }
    }
  }

  return std::nullopt;
}

bool TryEmitAddSubHNFromNarrow(InstructionSelector* selector, OpIndex node,
                               const Simd128BinopOp& op) {
  DCHECK(op.kind == any_of(Simd128BinopOp::Kind::kI8x16SConvertI16x8,
                           Simd128BinopOp::Kind::kI8x16UConvertI16x8,
                           Simd128BinopOp::Kind::kI16x8SConvertI32x4,
                           Simd128BinopOp::Kind::kI16x8UConvertI32x4));
  if (!selector->CanCover(node, op.left()) ||
      !selector->CanCover(node, op.right())) {
    return false;
  }
  const auto* low_shift = selector->TryCast<Simd128ShiftOp>(op.left());
  const auto* high_shift = selector->TryCast<Simd128ShiftOp>(op.right());
  if (!low_shift || !high_shift || high_shift->kind != low_shift->kind) {
    return false;
  }
  const bool is_signed =
      op.kind == any_of(Simd128BinopOp::Kind::kI8x16SConvertI16x8,
                        Simd128BinopOp::Kind::kI16x8SConvertI32x4);
  if (low_shift->IsArithmeticShiftRight() != is_signed ||
      low_shift->input_element_rep() != op.input_element_rep()) {
    return false;
  }
  if (!selector->CanCover(op.left(), low_shift->input()) ||
      !selector->CanCover(op.right(), high_shift->input())) {
    return false;
  }

  std::optional<AddSubHNMatch> low = TryMatchAddSubHN(selector, *low_shift);
  if (!low) {
    return false;
  }
  std::optional<AddSubHNMatch> high = TryMatchAddSubHN(selector, *high_shift);
  if (!high) {
    return false;
  }

  Arm64OperandGenerator g(selector);
  InstructionOperand temp = g.TempSimd128Register();
  selector->Emit(low->low_opcode, temp, g.UseRegister(low->left),
                 g.UseRegister(low->right));
  selector->Emit(high->high_opcode, g.DefineSameAsFirst(node), temp,
                 g.UseRegister(high->left), g.UseRegister(high->right));
  return true;
}

}  // namespace

#define SIMD_VISIT_INT_NARROWING(Name, Instr, LaneSize)                \
  void InstructionSelector::Visit##Name(OpIndex node) {                \
    const Simd128BinopOp& op = Cast<Simd128BinopOp>(node);             \
    if (TryEmitAddSubHNFromNarrow(this, node, op)) {                   \
      return;                                                          \
    }                                                                  \
    Arm64OperandGenerator g(this);                                     \
    const InstructionCode lane_size = LaneSizeField::encode(LaneSize); \
    const InstructionOperand low = g.TempSimd128Register();            \
    Emit(kArm64##Instr | lane_size, low, g.UseRegister(op.left()));    \
    Emit(kArm64##Instr##2 | lane_size, g.DefineSameAsFirst(node), low, \
         g.UseRegister(op.right()));                                   \
  }

SIMD_VISIT_INT_NARROWING(I16x8SConvertI32x4, Sqxtn, LaneSize::kL32)
SIMD_VISIT_INT_NARROWING(I16x8UConvertI32x4, Sqxtun, LaneSize::kL32)
SIMD_VISIT_INT_NARROWING(I8x16SConvertI16x8, Sqxtn, LaneSize::kL16)
SIMD_VISIT_INT_NARROWING(I8x16UConvertI16x8, Sqxtun, LaneSize::kL16)
#undef SIMD_VISIT_INT_NARROWING

#define SIMD_VISIT_BINOP_LANE_SIZE(Name, instruction, LaneSize)          \
  void InstructionSelector::Visit##Name(OpIndex node) {                  \
    VisitRRR(this, instruction | LaneSizeField::encode(LaneSize), node); \
  }
SIMD_BINOP_LANE_SIZE_LIST(SIMD_VISIT_BINOP_LANE_SIZE)
#undef SIMD_VISIT_BINOP_LANE_SIZE
#undef SIMD_BINOP_LANE_SIZE_LIST

#define SIMD_VISIT_UNOP_LANE_SIZE(Name, instruction, LaneSize)          \
  void InstructionSelector::Visit##Name(OpIndex node) {                 \
    VisitRR(this, instruction | LaneSizeField::encode(LaneSize), node); \
  }
SIMD_UNOP_LANE_SIZE_LIST(SIMD_VISIT_UNOP_LANE_SIZE)
#undef SIMD_VISIT_UNOP_LANE_SIZE
#undef SIMD_UNOP_LANE_SIZE_LIST

using ShuffleMatcher =
    ValueMatcher<S128ImmediateParameter, IrOpcode::kI8x16Shuffle>;
using BinopWithShuffleMatcher = BinopMatcher<ShuffleMatcher, ShuffleMatcher,
                                             MachineRepresentation::kSimd128>;

namespace {
// Struct holding the result of pattern-matching a mul+dup.
struct MulWithDup {
  OpIndex input;     // Node holding the vector elements.
  OpIndex dup_node;  // Node holding the lane to multiply.
  int index;
  // Pattern-match is successful if dup_node is set.
  explicit operator bool() const { return dup_node.valid(); }
};

template <int LANES>
MulWithDup TryMatchMulWithDup(InstructionSelector* selector, OpIndex node) {
  static_assert(LANES == 4 || LANES == 2);
  // Pattern match:
  //   f32x4.mul(x, shuffle(x, y, indices)) => f32x4.mul(x, y, laneidx)
  //   f64x2.mul(x, shuffle(x, y, indices)) => f64x2.mul(x, y, laneidx)
  //   where shuffle(x, y, indices) = dup(x[laneidx]) or dup(y[laneidx])
  // f32x4.mul and f64x2.mul are commutative, so use BinopMatcher.
  OpIndex input;
  OpIndex dup_node;

  int index = 0;
  const Simd128BinopOp& mul = selector->Get(node).Cast<Simd128BinopOp>();
  const Operation& left = selector->Get(mul.left());
  const Operation& right = selector->Get(mul.right());

  // TODO(zhin): We can canonicalize first to avoid checking index < LANES.
  // e.g. shuffle(x, y, [16, 17, 18, 19...]) => shuffle(y, y, [0, 1, 2,
  // 3]...). But doing so can mutate the inputs of the shuffle node without
  // updating the shuffle immediates themselves. Fix that before we
  // canonicalize here. We don't want CanCover here because in many use cases,
  // the shuffle is generated early in the function, but the f32x4.mul happens
  // in a loop, which won't cover the shuffle since they are different basic
  // blocks.
  if (left.Is<Simd128ShuffleOp>() &&
      SimdShuffle::TryMatchSplat<LANES>(
          left.Cast<Simd128ShuffleOp>().shuffle.data(), &index)) {
    dup_node = left.input(index < LANES ? 0 : 1);
    input = mul.right();
  } else if (right.Is<Simd128ShuffleOp>() &&
             SimdShuffle::TryMatchSplat<LANES>(
                 right.Cast<Simd128ShuffleOp>().shuffle.data(), &index)) {
    dup_node = right.input(index < LANES ? 0 : 1);
    input = mul.left();
  }

  // Canonicalization would get rid of this too.
  index %= LANES;

  return {input, dup_node, index};
}

bool TryEmitI64x2MixedSignExtMul(InstructionSelector* selector, OpIndex node) {
  const Simd128BinopOp& op = selector->Cast<Simd128BinopOp>(node);
  using Kind = Simd128UnaryOp::Kind;
  const auto* signed_ext = selector->TryCast<Simd128UnaryOp>(op.left());
  const auto* unsigned_ext = selector->TryCast<Simd128UnaryOp>(op.right());
  if (signed_ext && unsigned_ext && selector->CanCover(node, op.left()) &&
      selector->CanCover(node, op.right())) {
    if (signed_ext->kind ==
        any_of(Kind::kI64x2UConvertI32x4Low, Kind::kI64x2UConvertI32x4High)) {
      std::swap(signed_ext, unsigned_ext);
    }
    const bool low = signed_ext->kind == Kind::kI64x2SConvertI32x4Low &&
                     unsigned_ext->kind == Kind::kI64x2UConvertI32x4Low;
    const bool high = signed_ext->kind == Kind::kI64x2SConvertI32x4High &&
                      unsigned_ext->kind == Kind::kI64x2UConvertI32x4High;
    if (low || high) {
      Arm64OperandGenerator g(selector);

      // Let a and b be the original signed and unsigned 32-bit lanes.
      InstructionOperand signed_input = g.UseRegister(signed_ext->input());
      InstructionOperand unsigned_input = g.UseRegister(unsigned_ext->input());

      // Replicate b's top bit across each 32-bit lane.
      //   mask = b[31] ? 0xffffffff : 0
      InstructionOperand sign_mask = g.TempSimd128Register();
      selector->Emit(kArm64IShrS | LaneSizeField::encode(LaneSize::kL32),
                     sign_mask, unsigned_input, g.TempImmediate(31));

      // Select a where b would be negative if interpreted as signed.
      //   correction_lanes = b[31] ? a : 0
      InstructionOperand correction_lanes = g.TempSimd128Register();
      selector->Emit(kArm64S128And, correction_lanes, sign_mask, signed_input);

      // Shift the selected low or high lanes into the upper 32 bits.
      //   correction = correction_lanes * 2^32
      InstructionOperand correction = g.TempSimd128Register();
      selector->Emit((high ? kArm64IShll2 : kArm64IShll) |
                         LaneSizeField::encode(LaneSize::kL64),
                     correction, correction_lanes);

      // Multiply the lanes as signed and accumulate the correction.
      // If b < 2^31, signed32(b) = b and correction = 0.
      // If b >= 2^31, signed32(b) = b - 2^32 and correction = a * 2^32.
      //   result = a * signed32(b) + correction = a * b
      selector->Emit((high ? kArm64Smlal2 : kArm64Smlal) |
                         LaneSizeField::encode(LaneSize::kL64),
                     g.DefineSameAsFirst(node), correction, signed_input,
                     unsigned_input);
      return true;
    }
  }
  return false;
}
}  // namespace

void InstructionSelector::VisitF32x4Mul(OpIndex node) {
  if (MulWithDup result = TryMatchMulWithDup<4>(this, node)) {
    Arm64OperandGenerator g(this);
    Emit(kArm64FMulElement | LaneSizeField::encode(LaneSize::kL32),
         g.DefineAsRegister(node), g.UseRegister(result.input),
         g.UseRegister(result.dup_node), g.UseImmediate(result.index));
  } else {
    return VisitRRR(this, kArm64FMul | LaneSizeField::encode(LaneSize::kL32),
                    node);
  }
}

void InstructionSelector::VisitF64x2Mul(OpIndex node) {
  if (MulWithDup result = TryMatchMulWithDup<2>(this, node)) {
    Arm64OperandGenerator g(this);
    Emit(kArm64FMulElement | LaneSizeField::encode(LaneSize::kL64),
         g.DefineAsRegister(node), g.UseRegister(result.input),
         g.UseRegister(result.dup_node), g.UseImmediate(result.index));
  } else {
    return VisitRRR(this, kArm64FMul | LaneSizeField::encode(LaneSize::kL64),
                    node);
  }
}

void InstructionSelector::VisitI64x2Mul(OpIndex node) {
  if (TryEmitI64x2MixedSignExtMul(this, node)) return;

  Arm64OperandGenerator g(this);
  const Simd128BinopOp& op = Cast<Simd128BinopOp>(node);
  OpIndex left = op.left();
  OpIndex right = op.right();

  // Call unpredicated SVE2 mul if supported, but keep in mind that the scalable
  // vector length is unknown when cross-compiling the built-ins.
  if (IsSupported(SVE2) &&
      (isolate() == nullptr || !isolate()->IsGeneratingEmbeddedBuiltins()) &&
      CpuFeatures::vlenb() == kSimd128Size) {
    return VisitRRR(this, kArm64IMul | LaneSizeField::encode(LaneSize::kL64),
                    node);
  }

  // This 2x64-bit multiplication is performed with several 32-bit
  // multiplications.

  // 64-bit numbers x and y, can be represented as:
  //   x = a + 2^32(b)
  //   y = c + 2^32(d)

  // A 64-bit multiplication is:
  //   x * y = ac + 2^32(ad + bc) + 2^64(bd)
  // note: `2^64(bd)` can be ignored, the value is too large to fit in
  // 64-bits.

  // This sequence implements a 2x64bit multiply, where the registers
  // `left` and `right` are split up into 32-bit components:
  //   left = |d|c|b|a|
  //   right = |h|g|f|e|
  //
  //   left * right = |cg + 2^32(ch + dg)|ae + 2^32(af + be)|

  // Reverse the 32-bit elements in the 64-bit words.
  //   |g|h|e|f|
  InstructionOperand rev64 = g.TempSimd128Register();
  Emit(kArm64S128Rev64 | LaneSizeField::encode(LaneSize::kL32), rev64,
       g.UseRegister(right));

  // Calculate the high half components.
  //   |dg|ch|be|af|
  InstructionOperand mul = g.TempSimd128Register();
  Emit(kArm64IMul | LaneSizeField::encode(LaneSize::kL32), mul, rev64,
       g.UseRegister(left));

  // Extract the low half components of left.
  // |c|a|
  InstructionOperand xtn1 = g.TempSimd128Register();
  Emit(kArm64S128ExtractNarrow | LaneSizeField::encode(LaneSize::kL32) |
           VectorLengthField::encode(VectorLength::kV64),
       xtn1, g.UseRegister(left));

  // Sum the respective high half components.
  // |dg+ch|be+af||dg+ch|be+af|
  InstructionOperand addp = g.TempSimd128Register();
  Emit(kArm64IAddp | LaneSizeField::encode(LaneSize::kL32), addp, mul, mul);

  // Extract the low half components of right.
  // |g|e|
  InstructionOperand xtn2 = g.TempSimd128Register();
  Emit(kArm64S128ExtractNarrow | LaneSizeField::encode(LaneSize::kL32) |
           VectorLengthField::encode(VectorLength::kV64),
       xtn2, g.UseRegister(right));

  // Shift the high half components, into the high half.
  // dst = |dg+ch << 32|be+af << 32|
  InstructionOperand dst = g.TempSimd128Register();
  Emit(kArm64IShll | LaneSizeField::encode(LaneSize::kL64), dst, addp);

  // Multiply the low components together, and accumulate with the high
  // half.
  // dst = |dst[1] + cg|dst[0] + ae|
  Emit(kArm64Umlal | LaneSizeField::encode(LaneSize::kL64),
       g.DefineSameAsFirst(node), dst, xtn2, xtn1);
}

namespace {

// Tries to match either input of a commutative binop to a given Opmask.
class SimdBinopMatcherTurboshaft {
 public:
  SimdBinopMatcherTurboshaft(InstructionSelector* selector, OpIndex node)
      : selector_(selector), node_(node) {
    const Simd128BinopOp& add_op = selector->Get(node).Cast<Simd128BinopOp>();
    DCHECK(Simd128BinopOp::IsCommutative(add_op.kind));
    input0_ = add_op.left();
    input1_ = add_op.right();
  }
  template <typename OpmaskT>
  bool InputMatches() {
    if (selector_->Get(input1_).Is<OpmaskT>()) {
      std::swap(input0_, input1_);
      return true;
    }
    return selector_->Get(input0_).Is<OpmaskT>();
  }
  OpIndex matched_input() const { return input0_; }
  OpIndex other_input() const { return input1_; }

 private:
  InstructionSelector* selector_;
  OpIndex node_;
  OpIndex input0_;
  OpIndex input1_;
};

template <typename OpmaskT>
bool ShraHelper(InstructionSelector* selector, OpIndex node, LaneSize lane_size,
                InstructionCode shra_code, InstructionCode add_code) {
  Arm64OperandGenerator g(selector);
  SimdBinopMatcherTurboshaft m(selector, node);
  if (!m.InputMatches<OpmaskT>() ||
      !selector->CanCover(node, m.matched_input())) {
    return false;
  }
  const Simd128ShiftOp& shiftop =
      selector->Get(m.matched_input()).Cast<Simd128ShiftOp>();
  int64_t constant;
  if (!selector->MatchSignedIntegralConstant(shiftop.shift(), &constant)) {
    return false;
  }

  // Matches (a & b) + ((a ^ b) >> 1) or (a & b) + ((b ^ a) >> 1)
  // Since a + b = 2 x (a & b) + (a ^ b), right shift for a half-add
  // floor((a + b) / 2) = (a & b) + ((a ^ b) >> 1)
  if (lane_size != LaneSize::kL64 &&
      (constant & (LaneSizeBits(lane_size) - 1)) == 1 &&
      selector->Get(m.other_input()).Is<turboshaft::Opmask::kSimd128And>() &&
      selector->Get(shiftop.input()).Is<turboshaft::Opmask::kSimd128Xor>() &&
      selector->CanCover(node, m.other_input()) &&
      selector->CanCover(m.matched_input(), shiftop.input())) {
    const auto& and_op = selector->Get(m.other_input()).Cast<Simd128BinopOp>();
    const auto& xor_op = selector->Get(shiftop.input()).Cast<Simd128BinopOp>();

    if ((and_op.left() == xor_op.left() && and_op.right() == xor_op.right()) ||
        (and_op.left() == xor_op.right() && and_op.right() == xor_op.left())) {
      const InstructionCode half_add_code =
          shra_code == kArm64Ssra ? kArm64Shadd : kArm64Uhadd;
      selector->Emit(half_add_code | LaneSizeField::encode(lane_size),
                     g.DefineAsRegister(node), g.UseRegister(and_op.left()),
                     g.UseRegister(and_op.right()));
      return true;
    }
  }

  // If shifting by zero, just do the addition
  if (constant % LaneSizeBits(lane_size) == 0) {
    selector->Emit(add_code | LaneSizeField::encode(lane_size),
                   g.DefineAsRegister(node), g.UseRegister(shiftop.input()),
                   g.UseRegister(m.other_input()));
  } else {
    selector->Emit(shra_code | LaneSizeField::encode(lane_size),
                   g.DefineSameAsFirst(node), g.UseRegister(m.other_input()),
                   g.UseRegister(shiftop.input()),
                   g.UseImmediate(shiftop.shift()));
  }
  return true;
}

template <typename OpmaskT>
bool AdalpHelper(InstructionSelector* selector, OpIndex node,
                 LaneSize lane_size, InstructionCode adalp_code) {
  Arm64OperandGenerator g(selector);
  SimdBinopMatcherTurboshaft m(selector, node);
  if (!m.InputMatches<OpmaskT>() ||
      !selector->CanCover(node, m.matched_input())) {
    return false;
  }
  selector->Emit(adalp_code | LaneSizeField::encode(lane_size),
                 g.DefineSameAsFirst(node), g.UseRegister(m.other_input()),
                 g.UseRegister(selector->Get(m.matched_input()).input(0)));
  return true;
}

template <typename OpmaskT>
bool MlaHelper(InstructionSelector* selector, OpIndex node,
               InstructionCode mla_code) {
  Arm64OperandGenerator g(selector);
  SimdBinopMatcherTurboshaft m(selector, node);
  if (!m.InputMatches<OpmaskT>() ||
      !selector->CanCover(node, m.matched_input())) {
    return false;
  }
  const Operation& mul = selector->Get(m.matched_input());
  selector->Emit(mla_code, g.DefineSameAsFirst(node),
                 g.UseRegister(m.other_input()), g.UseRegister(mul.input(0)),
                 g.UseRegister(mul.input(1)));
  return true;
}

// Returns the multiply-accumulate opcode for an extended multiplication that
// produces lanes of the given size.
std::optional<ArchOpcode> TryGetMlalOpcode(Simd128BinopOp::Kind kind,
                                           LaneSize lane_size) {
  using Kind = Simd128BinopOp::Kind;
  switch (lane_size) {
    case LaneSize::kL16:
      switch (kind) {
        case Kind::kI16x8ExtMulLowI8x16S:
          return kArm64Smlal;
        case Kind::kI16x8ExtMulHighI8x16S:
          return kArm64Smlal2;
        case Kind::kI16x8ExtMulLowI8x16U:
          return kArm64Umlal;
        case Kind::kI16x8ExtMulHighI8x16U:
          return kArm64Umlal2;
        default:
          return {};
      }
    case LaneSize::kL32:
      switch (kind) {
        case Kind::kI32x4ExtMulLowI16x8S:
          return kArm64Smlal;
        case Kind::kI32x4ExtMulHighI16x8S:
          return kArm64Smlal2;
        case Kind::kI32x4ExtMulLowI16x8U:
          return kArm64Umlal;
        case Kind::kI32x4ExtMulHighI16x8U:
          return kArm64Umlal2;
        default:
          return {};
      }
    case LaneSize::kL64:
      switch (kind) {
        case Kind::kI64x2ExtMulLowI32x4S:
          return kArm64Smlal;
        case Kind::kI64x2ExtMulHighI32x4S:
          return kArm64Smlal2;
        case Kind::kI64x2ExtMulLowI32x4U:
          return kArm64Umlal;
        case Kind::kI64x2ExtMulHighI32x4U:
          return kArm64Umlal2;
        default:
          return {};
      }
    default:
      return {};
  }
}

// Selects S/Umlal(2)(acc, x, y) for Add(acc, ExtMul(x, y)), and two of them
// for Add(acc, Shl(ExtMul(x, y), 1)).
bool TryEmitWideningMulAdd(InstructionSelector* selector, OpIndex node,
                           LaneSize lane_size, Simd128ShiftOp::Kind shl_kind) {
  Arm64OperandGenerator g(selector);
  const Simd128BinopOp& add = selector->Cast<Simd128BinopOp>(node);
  // A self-addition keeps the addend live as the accumulator.
  if (add.left() == add.right()) return false;
  for (int i = 0; i < 2; ++i) {
    OpIndex addend = add.input(i);
    OpIndex mul_index = addend;
    bool is_doubled = false;
    if (const Simd128ShiftOp* shl =
            selector->Get(addend).TryCast<Simd128ShiftOp>()) {
      int64_t shift;
      if (shl->kind != shl_kind ||
          !selector->MatchSignedIntegralConstant(shl->shift(), &shift) ||
          (shift & (LaneSizeBits(lane_size) - 1)) != 1) {
        continue;
      }
      mul_index = shl->input();
      is_doubled = true;
    }

    const Simd128BinopOp* mul =
        selector->Get(mul_index).TryCast<Simd128BinopOp>();
    if (mul == nullptr) continue;
    std::optional<ArchOpcode> opcode = TryGetMlalOpcode(mul->kind, lane_size);
    if (!opcode.has_value() || !selector->CanCover(node, addend) ||
        (is_doubled && !selector->CanCover(addend, mul_index))) {
      continue;
    }

    InstructionCode code = *opcode | LaneSizeField::encode(lane_size);
    InstructionOperand acc = g.UseRegister(add.input(1 - i));
    if (is_doubled) {
      int vreg =
          UnallocatedOperand::cast(g.TempSimd128Register()).virtual_register();
      selector->Emit(code, g.DefineSameAsFirstForVreg(vreg), acc,
                     g.UseRegister(mul->left()), g.UseRegister(mul->right()));
      acc = g.UseRegisterForVreg(vreg);
    }
    selector->Emit(code, g.DefineSameAsFirst(node), acc,
                   g.UseRegister(mul->left()), g.UseRegister(mul->right()));
    return true;
  }
  return false;
}

template <typename OpmaskT>
bool sha3helper(InstructionSelector* selector, OpIndex node,
                InstructionCode sha3_code) {
  Arm64OperandGenerator g(selector);
  SimdBinopMatcherTurboshaft m(selector, node);
  if (!m.InputMatches<OpmaskT>() ||
      !selector->CanCover(node, m.matched_input())) {
    return false;
  }
  const Operation& matched = selector->Get(m.matched_input());
  selector->Emit(
      sha3_code, g.DefineSameAsFirst(node), g.UseRegister(m.other_input()),
      g.UseRegister(matched.input(0)), g.UseRegister(matched.input(1)));
  return true;
}

}  // namespace

void InstructionSelector::VisitS128Xor(OpIndex node) {
  Arm64OperandGenerator g(this);

  if (!CpuFeatures::IsSupported(SHA3)) {
    return VisitRRR(this, kArm64S128Xor, node);
  }

  if (sha3helper<Opmask::kSimd128AndNot>(this, node, kArm64Bcax) ||
      sha3helper<Opmask::kSimd128Xor>(this, node, kArm64Eor3))
    return;

  return VisitRRR(this, kArm64S128Xor, node);
}

namespace {

// Used in ADDL, ADDW, SUBL, and SUBW instructions.
template <Simd128UnaryOp::Kind K>
bool CanOptimizeUnaryWithKind(InstructionSelector* selector, const OpIndex node,
                              OpIndex child) {
  const Simd128UnaryOp* op = selector->Get(child).TryCast<Simd128UnaryOp>();
  if (!op) return false;
  return op->kind == K && selector->CanCover(node, child);
}

template <Simd128UnaryOp::Kind K>
InstructionCode AddlOpcodeFromConvert() {
  switch (K) {
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low:
      return kArm64Uaddl;
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16High:
      return kArm64Uaddl2;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low:
      return kArm64Saddl;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16High:
      return kArm64Saddl2;
    default:
      UNREACHABLE();
  }
}

template <Simd128UnaryOp::Kind K>
InstructionCode AddwOpcodeFromConvert() {
  switch (K) {
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low:
      return kArm64Uaddw;
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16High:
      return kArm64Uaddw2;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low:
      return kArm64Saddw;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16High:
      return kArm64Saddw2;
    default:
      UNREACHABLE();
  }
}

template <Simd128UnaryOp::Kind K>
bool TryEmitAdd(InstructionSelector* selector, const OpIndex node,
                LaneSize ta_size) {
  Arm64OperandGenerator g(selector);
  const Simd128BinopOp* add_op = selector->Get(node).TryCast<Simd128BinopOp>();
  bool left = CanOptimizeUnaryWithKind<K>(selector, node, add_op->left());
  bool right = CanOptimizeUnaryWithKind<K>(selector, node, add_op->right());
  if (left && right) {  // ADDL
    int opcode = AddlOpcodeFromConvert<K>();
    OpIndex vn = selector->Get(add_op->left()).Cast<Simd128UnaryOp>().input();
    OpIndex vm = selector->Get(add_op->right()).Cast<Simd128UnaryOp>().input();
    selector->Emit(opcode | LaneSizeField::encode(ta_size),
                   g.DefineAsRegister(node), g.UseRegister(vn),
                   g.UseRegister(vm));
    return true;
  } else if (left) {  // ADDW, optimising left
    int opcode = AddwOpcodeFromConvert<K>();
    OpIndex vm = selector->Get(add_op->left()).Cast<Simd128UnaryOp>().input();
    selector->Emit(opcode | LaneSizeField::encode(ta_size),
                   g.DefineAsRegister(node), g.UseRegister(add_op->right()),
                   g.UseRegister(vm));
    return true;
  } else if (right) {  // ADDW, optimising right
    int opcode = AddwOpcodeFromConvert<K>();
    OpIndex vm = selector->Get(add_op->right()).Cast<Simd128UnaryOp>().input();
    selector->Emit(opcode | LaneSizeField::encode(ta_size),
                   g.DefineAsRegister(node), g.UseRegister(add_op->left()),
                   g.UseRegister(vm));
    return true;
  }
  return false;
}

// ARM64 has no single instruction for i32x4.dot_i16x8_s, so a standalone dot
// product lowers to SMULL + SMULL2 + ADDP. Because lane-wise wrapping i32 adds
// commute with the pairwise add:
//
//   dot(a0, b0) + dot(a1, b1) + ...
//     == ADDP(SMULL(a0, b0) + SMULL(a1, b1) + ...,
//             SMULL2(a0, b0) + SMULL2(a1, b1) + ...)
//
// When an I32x4Add tree sums two or more dot products, accumulate the low and
// high 16-bit products with SMULL/SMULL2 followed by SMLAL/SMLAL2, fold them
// with a single ADDP, accumulate any widening multiplies (SMLAL/SMLAL2 or
// UMLAL/UMLAL2), and add any remaining addends with ADD.
bool TryEmitSumOfDotProducts(InstructionSelector* selector, OpIndex node) {
  // Every i32x4 add retries this on its own subtree, so bounding the walk keeps
  // lowering linear.
  static constexpr size_t kMaxVisitedAdds = 8;
  // A fused dot product keeps both of its inputs live until the root add
  // instead of until the dot product.
  static constexpr size_t kMaxDotProducts = 6;
  static constexpr size_t kMaxLeaves = kMaxVisitedAdds + 2;

  base::SmallVector<OpIndex, kMaxDotProducts> dot_products;
  base::SmallVector<OpIndex, kMaxLeaves> multiplies;
  base::SmallVector<OpIndex, kMaxLeaves> other_addends;
  size_t visited_adds = 0;

  auto is_fusable_multiply = [](Simd128BinopOp::Kind kind) {
    switch (kind) {
      case Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S:
      case Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8S:
      case Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U:
      case Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8U:
        return true;
      default:
        return false;
    }
  };

  auto is_i32x4_add = [&](OpIndex op) {
    const Simd128BinopOp* binop = selector->Get(op).TryCast<Simd128BinopOp>();
    return binop && binop->kind == Simd128BinopOp::Kind::kI32x4Add;
  };

  auto collect_children = [&](auto& self, OpIndex parent,
                              const Simd128BinopOp& add) -> void {
    // Visit non-add children before recursing into inner I32x4Add subtrees so
    // dot products closer to the root claim kMaxDotProducts first and any
    // remaining inner I32x4Add prefix stays intact in other_addends.
    if (is_i32x4_add(add.left()) && !is_i32x4_add(add.right())) {
      size_t dots_before = dot_products.size();
      size_t muls_before = multiplies.size();
      size_t others_before = other_addends.size();
      self(self, parent, add.right());
      size_t dots_mid = dot_products.size();
      size_t muls_mid = multiplies.size();
      size_t others_mid = other_addends.size();
      self(self, parent, add.left());
      std::rotate(dot_products.begin() + dots_before,
                  dot_products.begin() + dots_mid, dot_products.end());
      std::rotate(multiplies.begin() + muls_before,
                  multiplies.begin() + muls_mid, multiplies.end());
      std::rotate(other_addends.begin() + others_before,
                  other_addends.begin() + others_mid, other_addends.end());
    } else {
      self(self, parent, add.left());
      self(self, parent, add.right());
    }
  };

  auto collect = [&](auto& self, OpIndex parent, OpIndex addend) -> void {
    if (!selector->CanCover(parent, addend) ||
        !selector->Get(addend).saturated_use_count.Is(1)) {
      other_addends.push_back(addend);
      return;
    }
    const Simd128BinopOp* binop =
        selector->Get(addend).TryCast<Simd128BinopOp>();
    if (!binop) {
      other_addends.push_back(addend);
      return;
    }
    if (binop->kind == Simd128BinopOp::Kind::kI32x4DotI16x8S &&
        dot_products.size() < kMaxDotProducts) {
      dot_products.push_back(addend);
      return;
    }
    if (is_fusable_multiply(binop->kind)) {
      multiplies.push_back(addend);
      return;
    }
    if (binop->kind == Simd128BinopOp::Kind::kI32x4Add &&
        visited_adds < kMaxVisitedAdds &&
        dot_products.size() < kMaxDotProducts) {
      ++visited_adds;
      size_t fused_leaves = dot_products.size() + multiplies.size();
      size_t other_addends_size = other_addends.size();
      collect_children(self, addend, *binop);
      // Flattening a subtree with nothing to fuse would turn its balanced adds
      // into a serial chain.
      if (dot_products.size() + multiplies.size() == fused_leaves) {
        other_addends.resize(other_addends_size);
        other_addends.push_back(addend);
      }
      return;
    }
    other_addends.push_back(addend);
  };

  const Simd128BinopOp& root = selector->Get(node).Cast<Simd128BinopOp>();
  DCHECK_EQ(root.kind, Simd128BinopOp::Kind::kI32x4Add);
  collect_children(collect, node, root);

  if (dot_products.size() < 2) {
    return false;
  }

  Arm64OperandGenerator g(selector);
  auto emit_accumulate = [&](InstructionCode opcode, InstructionOperand acc,
                             OpIndex left, OpIndex right,
                             bool is_final) -> InstructionOperand {
    if (is_final) {
      selector->Emit(opcode, g.DefineSameAsFirst(node), acc,
                     g.UseRegister(left), g.UseRegister(right));
      return InstructionOperand();
    }
    InstructionOperand next = g.TempSimd128Register();
    int next_vreg = UnallocatedOperand::cast(next).virtual_register();
    selector->Emit(opcode, g.DefineSameAsFirstForVreg(next_vreg), acc,
                   g.UseRegister(left), g.UseRegister(right));
    return g.UseRegisterForVreg(next_vreg);
  };

  constexpr InstructionCode kLaneSize = LaneSizeField::encode(LaneSize::kL32);
  const Simd128BinopOp& first_dot =
      selector->Get(dot_products[0]).Cast<Simd128BinopOp>();
  InstructionOperand low = g.TempSimd128Register();
  InstructionOperand high = g.TempSimd128Register();
  selector->Emit(kArm64Smull | kLaneSize, low, g.UseRegister(first_dot.left()),
                 g.UseRegister(first_dot.right()));
  selector->Emit(kArm64Smull2 | kLaneSize, high,
                 g.UseRegister(first_dot.left()),
                 g.UseRegister(first_dot.right()));
  for (size_t i = 1; i < dot_products.size(); ++i) {
    const Simd128BinopOp& dot =
        selector->Get(dot_products[i]).Cast<Simd128BinopOp>();
    low = emit_accumulate(kArm64Smlal | kLaneSize, low, dot.left(), dot.right(),
                          false);
    high = emit_accumulate(kArm64Smlal2 | kLaneSize, high, dot.left(),
                           dot.right(), false);
  }

  if (multiplies.empty() && other_addends.empty()) {
    selector->Emit(kArm64IAddp | kLaneSize, g.DefineAsRegister(node), low,
                   high);
    return true;
  }

  InstructionOperand sum = g.TempSimd128Register();
  selector->Emit(kArm64IAddp | kLaneSize, sum, low, high);

  for (size_t i = 0; i < multiplies.size(); ++i) {
    const Simd128BinopOp& mul =
        selector->Get(multiplies[i]).Cast<Simd128BinopOp>();
    InstructionCode opcode = kArchNop;
    switch (mul.kind) {
      case Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S:
        opcode = kArm64Smlal | kLaneSize;
        break;
      case Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8S:
        opcode = kArm64Smlal2 | kLaneSize;
        break;
      case Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U:
        opcode = kArm64Umlal | kLaneSize;
        break;
      case Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8U:
        opcode = kArm64Umlal2 | kLaneSize;
        break;
      default:
        UNREACHABLE();
    }
    bool is_final = (i + 1 == multiplies.size()) && other_addends.empty();
    sum = emit_accumulate(opcode, sum, mul.left(), mul.right(), is_final);
  }

  for (size_t i = 0; i < other_addends.size(); ++i) {
    bool is_final = (i + 1 == other_addends.size());
    InstructionOperand dst =
        is_final ? g.DefineAsRegister(node) : g.TempSimd128Register();
    selector->Emit(kArm64IAdd | kLaneSize, dst, sum,
                   g.UseRegister(other_addends[i]));
    sum = dst;
  }
  return true;
}
}  // namespace

void InstructionSelector::VisitI64x2Add(OpIndex node) {
  if (ShraHelper<Opmask::kSimd128I64x2ShrS>(this, node, LaneSize::kL64,
                                            kArm64Ssra, kArm64IAdd) ||
      ShraHelper<Opmask::kSimd128I64x2ShrU>(this, node, LaneSize::kL64,
                                            kArm64Usra, kArm64IAdd)) {
    return;
  }
  if (TryEmitAdd<Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low>(
          this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI64x2UConvertI32x4High>(
                 this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low>(
                 this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI64x2SConvertI32x4High>(
                 this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitWideningMulAdd(this, node, LaneSize::kL64,
                                   Simd128ShiftOp::Kind::kI64x2Shl)) {
    return;
  } else {
    VisitRRR(this, kArm64IAdd | LaneSizeField::encode(LaneSize::kL64), node);
  }
}

void InstructionSelector::VisitI8x16Add(OpIndex node) {
  if (!ShraHelper<Opmask::kSimd128I8x16ShrS>(this, node, LaneSize::kL8,
                                             kArm64Ssra, kArm64IAdd) &&
      !ShraHelper<Opmask::kSimd128I8x16ShrU>(this, node, LaneSize::kL8,
                                             kArm64Usra, kArm64IAdd)) {
    VisitRRR(this, kArm64IAdd | LaneSizeField::encode(LaneSize::kL8), node);
  }
}

#define VISIT_SIMD_ADD(Type, PairwiseType, LaneSize)                          \
  {                                                                           \
    /* Select Mla(z, x, y) for Add(x, Mul(y, z)). */                          \
    if (MlaHelper<Opmask::kSimd128##Type##Mul>(                               \
            this, node, kArm64Mla | LaneSizeField::encode(LaneSize))) {       \
      return;                                                                 \
    }                                                                         \
    /* Select S/Uadalp(x, y) for Add(x, ExtAddPairwise(y)). */                \
    if (AdalpHelper<Opmask::kSimd128##Type##ExtAddPairwise##PairwiseType##S>( \
            this, node, LaneSize, kArm64Sadalp) ||                            \
        AdalpHelper<Opmask::kSimd128##Type##ExtAddPairwise##PairwiseType##U>( \
            this, node, LaneSize, kArm64Uadalp)) {                            \
      return;                                                                 \
    }                                                                         \
    /* Select S/Usra(x, y) for Add(x, ShiftRight(y, imm)). */                 \
    if (ShraHelper<Opmask::kSimd128##Type##ShrS>(this, node, LaneSize,        \
                                                 kArm64Ssra, kArm64IAdd) ||   \
        ShraHelper<Opmask::kSimd128##Type##ShrU>(this, node, LaneSize,        \
                                                 kArm64Usra, kArm64IAdd)) {   \
      return;                                                                 \
    }                                                                         \
    /* Select S/Umlal(2) for widening multiply-accumulate. */                 \
    if (TryEmitWideningMulAdd(this, node, LaneSize,                           \
                              Simd128ShiftOp::Kind::k##Type##Shl)) {          \
      return;                                                                 \
    }                                                                         \
    VisitRRR(this, kArm64IAdd | LaneSizeField::encode(LaneSize), node);       \
  }

void InstructionSelector::VisitI32x4Add(OpIndex node) {
  if (TryEmitAdd<Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low>(
          this, node, LaneSize::kL32)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI32x4UConvertI16x8High>(
                 this, node, LaneSize::kL32)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low>(
                 this, node, LaneSize::kL32)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI32x4SConvertI16x8High>(
                 this, node, LaneSize::kL32)) {
    return;
  } else {
    const Simd128BinopOp& binop = Get(node).Cast<Simd128BinopOp>();
    auto TryEmitDotAdd = [this, node](OpIndex dot_node, OpIndex acc_node) {
      if (CanCover(node, dot_node)) {
        if (const auto* dot = Get(dot_node).TryCast<Simd128BinopOp>()) {
          using Kind = Simd128BinopOp::Kind;
          if (dot->kind ==
              any_of(Kind::kI32x4DotI8x16S, Kind::kI32x4DotI8x16U)) {
            ArchOpcode opcode = dot->kind == Kind::kI32x4DotI8x16S
                                    ? kArm64I32x4DotI8x16AddS
                                    : kArm64I32x4DotI8x16AddU;
            Arm64OperandGenerator g(this);
            InstructionOperand left = g.UseRegister(dot->left());
            InstructionOperand right = g.UseRegister(dot->right());
            InstructionOperand acc = g.UseRegister(acc_node);
            Emit(opcode, g.DefineSameAsInput(node, 2), left, right, acc);
            return true;
          }
        }
      }
      return false;
    };
    if (TryEmitDotAdd(binop.left(), binop.right()) ||
        TryEmitDotAdd(binop.right(), binop.left())) {
      return;
    }
    if (TryEmitSumOfDotProducts(this, node)) {
      return;
    }
    VISIT_SIMD_ADD(I32x4, I16x8, LaneSize::kL32)
  }
}

void InstructionSelector::VisitI16x8Add(OpIndex node) {
  if (TryEmitAdd<Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low>(
          this, node, LaneSize::kL16)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI16x8UConvertI8x16High>(
                 this, node, LaneSize::kL16)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low>(
                 this, node, LaneSize::kL16)) {
    return;
  } else if (TryEmitAdd<Simd128UnaryOp::Kind::kI16x8SConvertI8x16High>(
                 this, node, LaneSize::kL16)) {
    return;
  } else {
    VISIT_SIMD_ADD(I16x8, I8x16, LaneSize::kL16)
  }
}
#undef VISIT_SIMD_ADD

namespace {
template <Simd128UnaryOp::Kind K>
InstructionCode SublOpcodeFromConvert() {
  switch (K) {
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low:
      return kArm64Usubl;
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16High:
      return kArm64Usubl2;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low:
      return kArm64Ssubl;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16High:
      return kArm64Ssubl2;
    default:
      UNREACHABLE();
  }
}

template <Simd128UnaryOp::Kind K>
InstructionCode SubwOpcodeFromConvert() {
  switch (K) {
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low:
      return kArm64Usubw;
    case Simd128UnaryOp::Kind::kI64x2UConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4UConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8UConvertI8x16High:
      return kArm64Usubw2;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low:
      return kArm64Ssubw;
    case Simd128UnaryOp::Kind::kI64x2SConvertI32x4High:
    case Simd128UnaryOp::Kind::kI32x4SConvertI16x8High:
    case Simd128UnaryOp::Kind::kI16x8SConvertI8x16High:
      return kArm64Ssubw2;
    default:
      UNREACHABLE();
  }
}

template <Simd128UnaryOp::Kind K>
bool TryEmitSub(InstructionSelector* selector, const OpIndex node,
                LaneSize target_lane_size) {
  Arm64OperandGenerator g(selector);
  const Simd128BinopOp* sub_op = selector->Get(node).TryCast<Simd128BinopOp>();
  bool left = CanOptimizeUnaryWithKind<K>(selector, node, sub_op->left());
  bool right = CanOptimizeUnaryWithKind<K>(selector, node, sub_op->right());
  if (left && right) {  // SUBL
    int opcode = SublOpcodeFromConvert<K>();
    OpIndex vn = selector->Get(sub_op->left()).Cast<Simd128UnaryOp>().input();
    OpIndex vm = selector->Get(sub_op->right()).Cast<Simd128UnaryOp>().input();
    selector->Emit(opcode | LaneSizeField::encode(target_lane_size),
                   g.DefineAsRegister(node), g.UseRegister(vn),
                   g.UseRegister(vm));
    return true;
  } else if (right) {  // SUBW, optimising right
    int opcode = SubwOpcodeFromConvert<K>();
    OpIndex vm = selector->Get(sub_op->right()).Cast<Simd128UnaryOp>().input();
    selector->Emit(opcode | LaneSizeField::encode(target_lane_size),
                   g.DefineAsRegister(node), g.UseRegister(sub_op->left()),
                   g.UseRegister(vm));
    return true;
  }
  // NB: There is no SUBW that optimises left
  return false;
}
}  // namespace

void InstructionSelector::VisitI64x2Sub(OpIndex node) {
  if (TryEmitSub<Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low>(
          this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI64x2UConvertI32x4High>(
                 this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low>(
                 this, node, LaneSize::kL64)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI64x2SConvertI32x4High>(
                 this, node, LaneSize::kL64)) {
    return;
  } else {
    VisitRRR(this, kArm64ISub | LaneSizeField::encode(LaneSize::kL64), node);
  }
}

#define VISIT_SIMD_SUB(Type, LaneSize)                                    \
  {                                                                       \
    Arm64OperandGenerator g(this);                                        \
    const Simd128BinopOp& sub = Get(node).Cast<Simd128BinopOp>();         \
    const Operation& right = Get(sub.right());                            \
    /* Select Mls(z, x, y) for Sub(z, Mul(x, y)). */                      \
    if (right.Is<Opmask::kSimd128##Type##Mul>() &&                        \
        CanCover(node, sub.right())) {                                    \
      Emit(kArm64Mls | LaneSizeField::encode(LaneSize),                   \
           g.DefineSameAsFirst(node), g.UseRegister(sub.left()),          \
           g.UseRegister(right.input(0)), g.UseRegister(right.input(1))); \
      return;                                                             \
    }                                                                     \
    VisitRRR(this, kArm64ISub | LaneSizeField::encode(LaneSize), node);   \
  }

void InstructionSelector::VisitI32x4Sub(OpIndex node) {
  if (TryEmitSub<Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low>(
          this, node, LaneSize::kL32)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI32x4UConvertI16x8High>(
                 this, node, LaneSize::kL32)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low>(
                 this, node, LaneSize::kL32)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI32x4SConvertI16x8High>(
                 this, node, LaneSize::kL32)) {
    return;
  } else {
    VISIT_SIMD_SUB(I32x4, LaneSize::kL32)
  }
}

void InstructionSelector::VisitI16x8Sub(OpIndex node) {
  if (TryEmitSub<Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low>(
          this, node, LaneSize::kL16)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI16x8UConvertI8x16High>(
                 this, node, LaneSize::kL16)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low>(
                 this, node, LaneSize::kL16)) {
    return;
  } else if (TryEmitSub<Simd128UnaryOp::Kind::kI16x8SConvertI8x16High>(
                 this, node, LaneSize::kL16)) {
    return;
  } else {
    VISIT_SIMD_SUB(I16x8, LaneSize::kL16)
  }
}
#undef VISIT_SIMD_SUB

namespace {
void VisitSimdReduce(InstructionSelector* selector, OpIndex node,
                     InstructionCode opcode) {
  Arm64OperandGenerator g(selector);
  selector->Emit(opcode, g.DefineAsRegister(node),
                 g.UseRegister(selector->Get(node).input(0)));
}

}  // namespace

#define VISIT_SIMD_REDUCE(Type, Opcode)                            \
  void InstructionSelector::Visit##Type##AddReduce(OpIndex node) { \
    VisitSimdReduce(this, node, Opcode);                           \
  }

VISIT_SIMD_REDUCE(I8x16, kArm64IAddv | LaneSizeField::encode(LaneSize::kL8))
VISIT_SIMD_REDUCE(I16x8, kArm64IAddv | LaneSizeField::encode(LaneSize::kL16))
VISIT_SIMD_REDUCE(I32x4, kArm64IAddv | LaneSizeField::encode(LaneSize::kL32))
VISIT_SIMD_REDUCE(I64x2, kArm64IAddpScalar)
VISIT_SIMD_REDUCE(F64x2,
                  kArm64FAddpScalar | LaneSizeField::encode(LaneSize::kL64))
#undef VISIT_SIMD_REDUCE

void InstructionSelector::VisitF32x4AddReduce(OpIndex node) {
  Arm64OperandGenerator g(this);
  InstructionOperand temp = g.TempSimd128Register();
  OpIndex input = this->Get(node).input(0);
  Emit(kArm64FAddp | LaneSizeField::encode(LaneSize::kL32), temp,
       g.UseRegister(input), g.UseRegister(input));
  Emit(kArm64FAddpScalar | LaneSizeField::encode(LaneSize::kL32),
       g.DefineAsRegister(node), temp);
}

void InstructionSelector::VisitI32x4AddPairwise(OpIndex node) {
  Arm64OperandGenerator g(this);
  Emit(kArm64IAddp | LaneSizeField::encode(LaneSize::kL32),
       g.DefineAsRegister(node), g.UseRegister(Get(node).input(0)),
       g.UseRegister(Get(node).input(1)));
}

#define VISIT_SIMD_CM(Type, T, CmOp, CmOpposite, LaneSize)                   \
  void InstructionSelector::Visit##Type##CmOp(OpIndex node) {                \
    Arm64OperandGenerator g(this);                                           \
    const Simd128BinopOp& op = Cast<Simd128BinopOp>(node);                   \
    OpIndex left = op.left();                                                \
    OpIndex right = op.right();                                              \
    if (isSimdZero(this, left)) {                                            \
      Emit(kArm64##T##CmOpposite | LaneSizeField::encode(LaneSize),          \
           g.DefineAsRegister(node), g.UseRegister(right));                  \
      return;                                                                \
    } else if (isSimdZero(this, right)) {                                    \
      Emit(kArm64##T##CmOp | LaneSizeField::encode(LaneSize),                \
           g.DefineAsRegister(node), g.UseRegister(left));                   \
      return;                                                                \
    }                                                                        \
    VisitRRR(this, kArm64##T##CmOp | LaneSizeField::encode(LaneSize), node); \
  }

VISIT_SIMD_CM(F64x2, F, Eq, Eq, LaneSize::kL64)
VISIT_SIMD_CM(F64x2, F, Ne, Ne, LaneSize::kL64)
VISIT_SIMD_CM(F64x2, F, Lt, Gt, LaneSize::kL64)
VISIT_SIMD_CM(F64x2, F, Le, Ge, LaneSize::kL64)
VISIT_SIMD_CM(F32x4, F, Eq, Eq, LaneSize::kL32)
VISIT_SIMD_CM(F32x4, F, Ne, Ne, LaneSize::kL32)
VISIT_SIMD_CM(F32x4, F, Lt, Gt, LaneSize::kL32)
VISIT_SIMD_CM(F32x4, F, Le, Ge, LaneSize::kL32)
VISIT_SIMD_CM(F16x8, F, Eq, Eq, LaneSize::kL16)
VISIT_SIMD_CM(F16x8, F, Ne, Ne, LaneSize::kL16)
VISIT_SIMD_CM(F16x8, F, Lt, Gt, LaneSize::kL16)
VISIT_SIMD_CM(F16x8, F, Le, Ge, LaneSize::kL16)

VISIT_SIMD_CM(I64x2, I, Eq, Eq, LaneSize::kL64)
VISIT_SIMD_CM(I64x2, I, Ne, Ne, LaneSize::kL64)
VISIT_SIMD_CM(I64x2, I, GtS, LtS, LaneSize::kL64)
VISIT_SIMD_CM(I64x2, I, GeS, LeS, LaneSize::kL64)
VISIT_SIMD_CM(I32x4, I, Eq, Eq, LaneSize::kL32)
VISIT_SIMD_CM(I32x4, I, Ne, Ne, LaneSize::kL32)
VISIT_SIMD_CM(I32x4, I, GtS, LtS, LaneSize::kL32)
VISIT_SIMD_CM(I32x4, I, GeS, LeS, LaneSize::kL32)
VISIT_SIMD_CM(I16x8, I, Eq, Eq, LaneSize::kL16)
VISIT_SIMD_CM(I16x8, I, Ne, Ne, LaneSize::kL16)
VISIT_SIMD_CM(I16x8, I, GtS, LtS, LaneSize::kL16)
VISIT_SIMD_CM(I16x8, I, GeS, LeS, LaneSize::kL16)
VISIT_SIMD_CM(I8x16, I, Eq, Eq, LaneSize::kL8)
VISIT_SIMD_CM(I8x16, I, Ne, Ne, LaneSize::kL8)
VISIT_SIMD_CM(I8x16, I, GtS, LtS, LaneSize::kL8)
VISIT_SIMD_CM(I8x16, I, GeS, LeS, LaneSize::kL8)
#undef VISIT_SIMD_CM

void InstructionSelector::VisitS128Select(OpIndex node) {
  Arm64OperandGenerator g(this);
  const Simd128TernaryOp& op = Cast<Simd128TernaryOp>(node);
  Emit(kArm64S128Select, g.DefineSameAsFirst(node), g.UseRegister(op.first()),
       g.UseRegister(op.second()), g.UseRegister(op.third()));
}

void InstructionSelector::VisitI8x16RelaxedLaneSelect(OpIndex node) {
  VisitS128Select(node);
}

void InstructionSelector::VisitI16x8RelaxedLaneSelect(OpIndex node) {
  VisitS128Select(node);
}

void InstructionSelector::VisitI32x4RelaxedLaneSelect(OpIndex node) {
  VisitS128Select(node);
}

void InstructionSelector::VisitI64x2RelaxedLaneSelect(OpIndex node) {
  VisitS128Select(node);
}

#define VISIT_SIMD_QFMOP(op, instruction, lsf)                    \
  void InstructionSelector::Visit##op(OpIndex node) {             \
    Arm64OperandGenerator g(this);                                \
    const Simd128TernaryOp& op = Cast<Simd128TernaryOp>(node);    \
    Emit(kArm64##instruction | LaneSizeField::encode(lsf),        \
         g.DefineSameAsInput(node, 2), g.UseRegister(op.first()), \
         g.UseRegister(op.second()), g.UseRegister(op.third()));  \
  }
VISIT_SIMD_QFMOP(F64x2Qfma, Ffma, LaneSize::kL64)
VISIT_SIMD_QFMOP(F64x2Qfms, Ffms, LaneSize::kL64)
VISIT_SIMD_QFMOP(F32x4Qfma, Ffma, LaneSize::kL32)
VISIT_SIMD_QFMOP(F32x4Qfms, Ffms, LaneSize::kL32)
VISIT_SIMD_QFMOP(F16x8Qfma, Ffma, LaneSize::kL16)
VISIT_SIMD_QFMOP(F16x8Qfms, Ffms, LaneSize::kL16)
#undef VISIT_SIMD_QFMOP

namespace {

void ArrangeShuffleTable(Arm64OperandGenerator* g, OpIndex input0,
                         OpIndex input1, InstructionOperand* src0,
                         InstructionOperand* src1) {
  if (input0 == input1) {
    // Unary, any q-register can be the table.
    *src0 = *src1 = g->UseRegister(input0);
  } else {
    // Binary, table registers must be consecutive.
    *src0 = g->UseFixed(input0, fp_fixed1);
    *src1 = g->UseFixed(input1, fp_fixed2);
  }
}

using CanonicalShuffle = SimdShuffle::CanonicalShuffle;
std::optional<InstructionCode> TryMapCanonicalShuffleToInstr(
    CanonicalShuffle shuffle) {
  using CanonicalToInstr = std::pair<CanonicalShuffle, InstructionCode>;

#define CANONICAL_TO_INSTR(canonical, opcode, size)                   \
  {                                                                   \
    CanonicalShuffle::canonical, opcode | LaneSizeField::encode(size) \
  }

  static constexpr std::array arch_shuffles = std::to_array<CanonicalToInstr>({
      CANONICAL_TO_INSTR(kS64x2Even, kArm64S128UnzipLeft, LaneSize::kL64),
      CANONICAL_TO_INSTR(kS64x2Odd, kArm64S128UnzipRight, LaneSize::kL64),
      CANONICAL_TO_INSTR(kS64x2ReverseBytes, kArm64S128Rev64, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS32x4Even, kArm64S128UnzipLeft, LaneSize::kL32),
      CANONICAL_TO_INSTR(kS32x4Odd, kArm64S128UnzipRight, LaneSize::kL32),
      CANONICAL_TO_INSTR(kS32x4InterleaveLowHalves, kArm64S128ZipLeft,
                         LaneSize::kL32),
      CANONICAL_TO_INSTR(kS32x4InterleaveHighHalves, kArm64S128ZipRight,
                         LaneSize::kL32),
      CANONICAL_TO_INSTR(kS32x4ReverseBytes, kArm64S128Rev32, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS32x2Reverse, kArm64S128Rev64, LaneSize::kL32),
      CANONICAL_TO_INSTR(kS32x4TransposeEven, kArm64S128TransposeLeft,
                         LaneSize::kL32),
      CANONICAL_TO_INSTR(kS32x4TransposeOdd, kArm64S128TransposeRight,
                         LaneSize::kL32),
      CANONICAL_TO_INSTR(kS16x8Even, kArm64S128UnzipLeft, LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x8Odd, kArm64S128UnzipRight, LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x4Even, kArm64S128LowUnzipLeft, LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x4Odd, kArm64S128LowUnzipRight, LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x8InterleaveLowHalves, kArm64S128ZipLeft,
                         LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x8InterleaveHighHalves, kArm64S128ZipRight,
                         LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x4InterleaveHighHalves, kArm64S128LowZipRight,
                         LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x2Reverse, kArm64S128Rev32, LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x4Reverse, kArm64S128Rev64, LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x8ReverseBytes, kArm64S128Rev16, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS16x8TransposeEven, kArm64S128TransposeLeft,
                         LaneSize::kL16),
      CANONICAL_TO_INSTR(kS16x8TransposeOdd, kArm64S128TransposeRight,
                         LaneSize::kL16),
      CANONICAL_TO_INSTR(kS8x16Even, kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x16Odd, kArm64S128UnzipRight, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x8Even, kArm64S128LowUnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x8Odd, kArm64S128LowUnzipRight, LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x16InterleaveLowHalves, kArm64S128ZipLeft,
                         LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x16InterleaveHighHalves, kArm64S128ZipRight,
                         LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x8InterleaveHighHalves, kArm64S128LowZipRight,
                         LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x16TransposeEven, kArm64S128TransposeLeft,
                         LaneSize::kL8),
      CANONICAL_TO_INSTR(kS8x16TransposeOdd, kArm64S128TransposeRight,
                         LaneSize::kL8),
  });
#undef CANONICAL_TO_INSTR

  for (const auto& [canonical, instr_opcode] : arch_shuffles) {
    if (canonical == shuffle) {
      return instr_opcode;
    }
  }
  return {};
}

using ShufflePair = std::pair<InstructionCode, InstructionCode>;
std::optional<ShufflePair> TryMapCanonicalShuffleToShufflePair(
    CanonicalShuffle shuffle) {
  using CanonicalToInstr = std::pair<CanonicalShuffle, ShufflePair>;

#define CANONICAL_TO_INSTRS(canonical, opcode1, size1, opcode2, size2) \
  {                                                                    \
    CanonicalShuffle::canonical, {                                     \
      opcode1 | LaneSizeField::encode(size1),                          \
          opcode2 | LaneSizeField::encode(size2)                       \
    }                                                                  \
  }

  static constexpr std::array arch_shuffles = std::to_array<CanonicalToInstr>({
      CANONICAL_TO_INSTRS(kS8x8DeinterleaveEvenEven, kArm64S128UnzipLeft,
                          LaneSize::kL8, kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x8DeinterleaveOddEven, kArm64S128UnzipRight,
                          LaneSize::kL8, kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x8DeinterleaveEvenOdd, kArm64S128UnzipLeft,
                          LaneSize::kL8, kArm64S128UnzipRight, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x8DeinterleaveOddOdd, kArm64S128UnzipRight,
                          LaneSize::kL8, kArm64S128UnzipRight, LaneSize::kL8),
      // 16x4 Arm64 instructions selected using special 8x8 patterns
      CANONICAL_TO_INSTRS(kS16x4DeinterleaveEvenEven, kArm64S128UnzipLeft,
                          LaneSize::kL16, kArm64S128UnzipLeft, LaneSize::kL16),
      CANONICAL_TO_INSTRS(kS16x4DeinterleaveOddEven, kArm64S128UnzipRight,
                          LaneSize::kL16, kArm64S128UnzipLeft, LaneSize::kL16),
      CANONICAL_TO_INSTRS(kS16x4DeinterleaveEvenOdd, kArm64S128UnzipLeft,
                          LaneSize::kL16, kArm64S128UnzipRight, LaneSize::kL16),
      CANONICAL_TO_INSTRS(kS16x4DeinterleaveOddOdd, kArm64S128UnzipRight,
                          LaneSize::kL16, kArm64S128UnzipRight, LaneSize::kL16),
  });
#undef CANONICAL_TO_INSTRS

  for (const auto& [canonical, instr_opcodes] : arch_shuffles) {
    if (canonical == shuffle) {
      return instr_opcodes;
    }
  }
  return {};
}

using ShuffleTriplet =
    std::tuple<InstructionCode, InstructionCode, InstructionCode>;
std::optional<ShuffleTriplet> TryMapCanonicalShuffleToShuffleTriplet(
    CanonicalShuffle shuffle) {
  using CanonicalToInstr = std::tuple<CanonicalShuffle, ShuffleTriplet>;

#define CANONICAL_TO_INSTRS(canonical, opcode1, size1, opcode2, size2, \
                            opcode3, size3)                            \
  {                                                                    \
    CanonicalShuffle::canonical, {                                     \
      opcode1 | LaneSizeField::encode(size1),                          \
          opcode2 | LaneSizeField::encode(size2),                      \
          opcode3 | LaneSizeField::encode(size3)                       \
    }                                                                  \
  }

  static constexpr std::array arch_shuffles = std::to_array<CanonicalToInstr>({
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveEvenEvenEven, kArm64S128UnzipLeft,
                          LaneSize::kL8, kArm64S128UnzipLeft, LaneSize::kL8,
                          kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveOddEvenEven, kArm64S128UnzipRight,
                          LaneSize::kL8, kArm64S128UnzipLeft, LaneSize::kL8,
                          kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveEvenOddEven, kArm64S128UnzipLeft,
                          LaneSize::kL8, kArm64S128UnzipRight, LaneSize::kL8,
                          kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveOddOddEven, kArm64S128UnzipRight,
                          LaneSize::kL8, kArm64S128UnzipRight, LaneSize::kL8,
                          kArm64S128UnzipLeft, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveEvenEvenOdd, kArm64S128UnzipLeft,
                          LaneSize::kL8, kArm64S128UnzipLeft, LaneSize::kL8,
                          kArm64S128UnzipRight, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveOddEvenOdd, kArm64S128UnzipRight,
                          LaneSize::kL8, kArm64S128UnzipLeft, LaneSize::kL8,
                          kArm64S128UnzipRight, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveEvenOddOdd, kArm64S128UnzipLeft,
                          LaneSize::kL8, kArm64S128UnzipRight, LaneSize::kL8,
                          kArm64S128UnzipRight, LaneSize::kL8),
      CANONICAL_TO_INSTRS(kS8x4DeinterleaveOddOddOdd, kArm64S128UnzipRight,
                          LaneSize::kL8, kArm64S128UnzipRight, LaneSize::kL8,
                          kArm64S128UnzipRight, LaneSize::kL8),
  });
#undef CANONICAL_TO_INSTRS

  for (const auto& [canonical, instr_opcodes] : arch_shuffles) {
    if (canonical == shuffle) {
      return instr_opcodes;
    }
  }
  return {};
}

template <size_t ShuffleSize>
bool TryCanonicalShuffle(InstructionSelector* selector, OpIndex node,
                         OpIndex input0, OpIndex input1,
                         std::array<uint8_t, ShuffleSize> shuffle)
  requires(ShuffleSize == kSimd128Size || ShuffleSize == kSimd128HalfSize ||
           ShuffleSize == kSimd128QuarterSize)
{
  const CanonicalShuffle canonical = SimdShuffle::TryMatchCanonical(shuffle);

  if (canonical == CanonicalShuffle::kUnknown) return false;

  Arm64OperandGenerator g(selector);
  // 1-1 canonical shuffle matching.
  if (auto instr_opcode = TryMapCanonicalShuffleToInstr(canonical);
      instr_opcode.has_value()) {
    selector->Emit(instr_opcode.value(), g.DefineAsRegister(node),
                   g.UseRegister(input0), g.UseRegister(input1));
    return true;
  }

  // Canonical shuffles that need a little more work.
  switch (canonical) {
    default:
      break;
    case CanonicalShuffle::kIdentity:
      // Bypass normal shuffle code generation in this case.
      selector->EmitIdentity(node, input0);
      return true;
    case CanonicalShuffle::kS32x4Reverse: {
      InstructionOperand temp = g.TempSimd128Register();
      selector->Emit(kArm64S128Rev64 | LaneSizeField::encode(LaneSize::kL32),
                     temp, g.UseRegister(input0), g.UseRegister(input1));
      selector->Emit(kArm64S128Extract, g.DefineAsRegister(node), temp, temp,
                     g.UseImmediate(8));
      return true;
    }
    case CanonicalShuffle::kS64x2Reverse:
      selector->Emit(kArm64S128Extract, g.DefineAsRegister(node),
                     g.UseRegister(input0), g.UseRegister(input1),
                     g.UseImmediate(8));
      return true;
    case CanonicalShuffle::kS16x8TopBottomInterleave: {
      // Move the least-significant half of the vector to even elements, and
      // the most-significant half to odd elements.
      InstructionOperand temp = g.TempSimd128Register();
      // Take the top half.
      selector->Emit(
          kArm64S128UnzipRight | LaneSizeField::encode(LaneSize::kL64), temp,
          g.UseRegister(input0), g.UseRegister(input0));
      // Interleave the top and bottom.
      selector->Emit(kArm64S128ZipLeft | LaneSizeField::encode(LaneSize::kL16),
                     g.DefineAsRegister(node), g.UseRegister(input0), temp);
      return true;
    }
  }

  if constexpr (ShuffleSize == kSimd128HalfSize ||
                ShuffleSize == kSimd128QuarterSize) {
    if (std::optional<ShufflePair> instr_opcodes =
            TryMapCanonicalShuffleToShufflePair(canonical)) {
      const InstructionCode opcode1 = instr_opcodes.value().first;
      const InstructionCode opcode2 = instr_opcodes.value().second;
      InstructionOperand temp = g.TempSimd128Register();
      selector->Emit(opcode1, temp, g.UseRegister(input0),
                     g.UseRegister(input1));
      selector->Emit(opcode2, g.DefineAsRegister(node), temp, temp);
      return true;
    }
  }

  if constexpr (ShuffleSize == kSimd128QuarterSize) {
    // Performing three operations can still be better than a TBL when we have
    // two inputs due to their fixed nature and the chances of copies being
    // introduced.
    if (input0 != input1) {
      if (std::optional<ShuffleTriplet> instr_opcodes =
              TryMapCanonicalShuffleToShuffleTriplet(canonical)) {
        const auto [opcode1, opcode2, opcode3] = *instr_opcodes;
        InstructionOperand temp1 = g.TempSimd128Register();
        InstructionOperand temp2 = g.TempSimd128Register();
        selector->Emit(opcode1, temp1, g.UseRegister(input0),
                       g.UseRegister(input1));
        selector->Emit(opcode2, temp2, temp1, temp1);
        selector->Emit(opcode3, g.DefineAsRegister(node), temp2, temp2);
        return true;
      }
    }
  }

  return false;
}

template <int32_t lane_size>
constexpr int32_t GetLaneCount() {
  return kVRegSizeInBits / lane_size;
}

template <int32_t lane_size>
OpIndex GetInput(OpIndex input0, OpIndex input1, int32_t lane) {
  int32_t lane_count = GetLaneCount<lane_size>();
  return (lane < lane_count) ? input0 : input1;
}

template <int32_t lane_size>
int32_t AdjustLane(int32_t lane) {
  constexpr int32_t lane_count = GetLaneCount<lane_size>();
  constexpr int32_t max_input0_lane = lane_count - 1;
  return lane & max_input0_lane;
}

template <int32_t lane_size>
void EmitShuffle1(InstructionSelector* selector, OpIndex node, OpIndex input0,
                  OpIndex input1, uint32_t shuffle) {
  OpIndex input = GetInput<lane_size>(input0, input1, shuffle);
  int32_t lane = AdjustLane<lane_size>(shuffle);
  Arm64OperandGenerator g(selector);
  // We only need to define one lane, as the rest are undefined, so just use a
  // dup (as it should be faster than a lane mov).
  selector->Emit(
      kArm64S128Dup | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
      g.DefineAsRegister(node), g.UseRegister(input), g.UseImmediate(lane));
}

template <int32_t lane_size>
void EmitShuffle2(InstructionSelector* selector, OpIndex node, OpIndex input0,
                  OpIndex input1, std::array<uint8_t, 2> shuffle) {
  Arm64OperandGenerator g(selector);
  // TODO(sparker): Recognise when we're shuffling the same lane, or adjacent
  // lanes.

  // We only need to define two lanes.
  InstructionOperand temp = g.TempSimd128Register();
  {
    // So, as with Shuffle1, just dup one lane.
    int32_t lane = shuffle[0];
    OpIndex input = GetInput<lane_size>(input0, input1, lane);
    lane = AdjustLane<lane_size>(lane);
    selector->Emit(
        kArm64S128Dup | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
        temp, g.UseRegister(input), g.UseImmediate(lane));
  }
  {
    // Then overwrite the other with a lane mov.
    int32_t lane = shuffle[1];
    OpIndex input = GetInput<lane_size>(input0, input1, lane);
    lane = AdjustLane<lane_size>(lane);
    selector->Emit(
        kArm64S128MoveLane | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
        g.DefineSameAsFirst(node), temp, g.UseRegister(input),
        g.UseImmediate(lane), g.UseImmediate(1));
  }
}

template <int32_t lane_size>
void EmitShuffle4(InstructionSelector* selector, OpIndex node, OpIndex input0,
                  OpIndex input1, std::array<uint8_t, 4> shuffle) {
  Arm64OperandGenerator g(selector);

  // Find first duplicate lane, if any.
  std::array<unsigned, 32> lane_counts = {0};
  for (uint8_t lane : shuffle) {
    DCHECK_LT(lane, lane_counts.size());
    ++lane_counts[lane];
  }
  int32_t duplicate_lane = -1;
  for (size_t lane = 0; lane < lane_counts.size(); ++lane) {
    if (lane_counts[lane] > 1) {
      duplicate_lane = static_cast<int32_t>(lane);
      break;
    }
  }

  if (duplicate_lane == -1) {
    // If no duplicate lane is found, then use a TBL if we've got a single
    // source.
    if (input0 == input1) {
      if constexpr (lane_size == 8) {
        uint32_t mask = SimdShuffle::Pack4Lanes(&shuffle[0]);
        InstructionOperand mask_vector = g.TempSimd128Register();
        selector->Emit(kArm64S128Const, mask_vector, g.UseImmediate(mask),
                       g.UseImmediate(mask), g.UseImmediate(mask),
                       g.UseImmediate(mask));
        selector->Emit(kArm64S128Tbl1, g.DefineAsRegister(node),
                       g.UseRegister(input0), mask_vector);
        return;
      } else if constexpr (lane_size == 16) {
        std::array<uint8_t, kSimd128HalfSize> mask;
        for (size_t i = 0; i < shuffle.size(); ++i) {
          uint8_t lane = shuffle[i];
          DCHECK_LT(lane, kSimd128HalfSize);
          mask[i * 2] = static_cast<uint8_t>(lane * 2);
          mask[i * 2 + 1] = static_cast<uint8_t>(lane * 2 + 1);
        }
        uint32_t mask_lo = SimdShuffle::Pack4Lanes(&mask[0]);
        uint32_t mask_hi = SimdShuffle::Pack4Lanes(&mask[4]);
        InstructionOperand mask_vector = g.TempSimd128Register();
        selector->Emit(kArm64S128Const, mask_vector, g.UseImmediate(mask_lo),
                       g.UseImmediate(mask_hi), g.UseImmediate(mask_lo),
                       g.UseImmediate(mask_hi));
        selector->Emit(kArm64S128Tbl1, g.DefineAsRegister(node),
                       g.UseRegister(input0), mask_vector);
        return;
      }
    }
    // If none is found, we'll just duplicate the first lane.
    duplicate_lane = shuffle[0];
  }

  bool is_only_dup = true;
  for (uint8_t lane : shuffle) {
    if (lane != duplicate_lane) {
      is_only_dup = false;
      break;
    }
  }

  // Insert the dup.
  OpIndex input = GetInput<lane_size>(input0, input1, duplicate_lane);
  InstructionOperand dup_output =
      is_only_dup ? g.DefineAsRegister(node) : g.TempSimd128Register();
  selector->Emit(
      kArm64S128Dup | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
      dup_output, g.UseUniqueRegister(input),
      g.UseImmediate(AdjustLane<lane_size>(duplicate_lane)));

  if (is_only_dup) return;

  // We have to ensure that node has a definition and we would like to do
  // that with the last operation that is emitted, so discover the greatest
  // index at which we could do it.
  uint32_t define_at_index = 0;
  for (int i = shuffle.size() - 1; i >= 0; --i) {
    if (shuffle[i] != duplicate_lane) {
      define_at_index = i;
      break;
    }
  }

  // Populate the remaining lanes with MoveLane.
  InstructionOperand current = dup_output;
  for (unsigned i = 0; i < shuffle.size(); ++i) {
    int32_t lane = shuffle[i];
    if (lane == duplicate_lane) continue;

    OpIndex input = GetInput<lane_size>(input0, input1, lane);
    lane = AdjustLane<lane_size>(lane);

    if (define_at_index == i) {
      selector->Emit(kArm64S128MoveLane |
                         LaneSizeField::encode(LaneSizeFromBits(lane_size)),
                     g.DefineSameAsFirst(node), current,
                     g.UseUniqueRegister(input), g.UseImmediate(lane),
                     g.UseImmediate(i));
    } else {
      InstructionOperand next = g.TempSimd128Register();
      int next_vreg = UnallocatedOperand::cast(next).virtual_register();
      selector->Emit(kArm64S128MoveLane |
                         LaneSizeField::encode(LaneSizeFromBits(lane_size)),
                     g.DefineSameAsFirstForVreg(next_vreg), current,
                     g.UseUniqueRegister(input), g.UseImmediate(lane),
                     g.UseImmediate(i));
      current = g.UseRegisterForVreg(next_vreg);
    }
  }
}

}  // namespace

void InstructionSelector::VisitI8x1Shuffle(OpIndex node) {
  Arm64OperandGenerator g(this);
  auto view = this->simd_shuffle_view(node);
  OpIndex input0 = view.input(0);
  OpIndex input1 = view.input(1);
  uint8_t shuffle = view.data()[0];
  EmitShuffle1<8>(this, node, input0, input1, shuffle);
}

void InstructionSelector::VisitI8x2Shuffle(OpIndex node) {
  Arm64OperandGenerator g(this);
  auto view = this->simd_shuffle_view(node);
  constexpr size_t shuffle_bytes = 2;
  OpIndex input0 = view.input(0);
  OpIndex input1 = view.input(1);
  std::array<uint8_t, shuffle_bytes> shuffle;
  std::copy(view.data(), view.data() + shuffle_bytes, shuffle.begin());

  uint8_t shuffle16x1;
  if (SimdShuffle::TryMatch16x1Shuffle(shuffle.data(), &shuffle16x1)) {
    EmitShuffle1<16>(this, node, input0, input1, shuffle16x1);
    return;
  } else {
    EmitShuffle2<8>(this, node, input0, input1, shuffle);
  }
}

void InstructionSelector::VisitI8x4Shuffle(OpIndex node) {
  Arm64OperandGenerator g(this);
  auto view = this->simd_shuffle_view(node);
  bool is_swizzle;
  constexpr size_t kShuffleBytes = 4;
  std::array<uint8_t, kShuffleBytes> shuffle;
  CanonicalizeShuffle<kSimd128Size, kSimd128QuarterSize>(view, shuffle.data(),
                                                         &is_swizzle);
  OpIndex input0 = view.input(0);
  OpIndex input1 = view.input(1);
  std::array<uint8_t, 2> shuffle16x2;
  uint8_t shuffle32x1;

  if (SimdShuffle::TryMatch32x1Shuffle(shuffle.data(), &shuffle32x1)) {
    EmitShuffle1<32>(this, node, input0, input1, shuffle32x1);
    return;
  }

  if (TryCanonicalShuffle(this, node, input0, input1, shuffle)) return;

  if (SimdShuffle::TryMatch16x2Shuffle(shuffle.data(), shuffle16x2.data())) {
    EmitShuffle2<16>(this, node, input0, input1, shuffle16x2);
  } else {
    EmitShuffle4<8>(this, node, input0, input1, shuffle);
  }
}

void InstructionSelector::VisitI8x8Shuffle(OpIndex node) {
  std::array<uint8_t, kSimd128HalfSize> shuffle;
  bool is_swizzle;
  auto view = this->simd_shuffle_view(node);
  CanonicalizeShuffle<kSimd128Size, kSimd128HalfSize>(view, shuffle.data(),
                                                      &is_swizzle);
  OpIndex input0 = view.input(0);
  OpIndex input1 = view.input(1);
  Arm64OperandGenerator g(this);

  if (TryCanonicalShuffle(this, node, input0, input1, shuffle)) return;

  uint8_t shuffle64x1;
  if (SimdShuffle::TryMatch64x1Shuffle(shuffle.data(), &shuffle64x1)) {
    EmitShuffle1<64>(this, node, input0, input1, shuffle64x1);
    return;
  }

  int index = 0;
  std::array<uint8_t, 2> shuffle32x2;
  if (SimdShuffle::TryMatch32x2Shuffle(shuffle.data(), shuffle32x2.data())) {
    if (SimdShuffle::TryMatchSplat<2>(shuffle32x2, &index)) {
      DCHECK(is_swizzle);
      Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL32),
           g.DefineAsRegister(node), g.UseRegister(input0),
           g.UseImmediate(index));
    } else {
      EmitShuffle2<32>(this, node, input0, input1, shuffle32x2);
    }
    return;
  }
  std::array<uint8_t, 4> shuffle16x4;
  if (SimdShuffle::TryMatch16x4Shuffle(shuffle.data(), shuffle16x4.data())) {
    if (SimdShuffle::TryMatchSplat<4>(shuffle16x4, &index)) {
      DCHECK(is_swizzle);
      Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL16),
           g.DefineAsRegister(node), g.UseRegister(input0),
           g.UseImmediate(index));
      return;
    } else {
      EmitShuffle4<16>(this, node, input0, input1, shuffle16x4);
      return;
    }
  }
  if (SimdShuffle::TryMatchSplat<16, kSimd128Size, kSimd128HalfSize>(
          shuffle.data(), &index)) {
    DCHECK(is_swizzle);
    Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL8),
         g.DefineAsRegister(node), g.UseRegister(input0),
         g.UseImmediate(index));
    return;
  }

  InstructionOperand src0, src1;
  ArrangeShuffleTable(&g, input0, input1, &src0, &src1);
  Emit(kArm64I8x16Shuffle, g.DefineAsRegister(node), src0, src1,
       g.UseImmediate(SimdShuffle::Pack4Lanes(&shuffle[0])),
       g.UseImmediate(SimdShuffle::Pack4Lanes(&shuffle[4])), g.UseImmediate(0),
       g.UseImmediate(0));
}

template <int LANES>
bool IsTopHalfSplat(std::array<uint8_t, LANES>& shuffle, int* index) {
  static constexpr int HALF_LANES = LANES / 2;
  std::array<uint8_t, HALF_LANES> top_shuffle;
  std::copy_n(shuffle.begin() + HALF_LANES, HALF_LANES, top_shuffle.begin());
  return SimdShuffle::TryMatchSplat<HALF_LANES>(top_shuffle, index);
}

void InstructionSelector::VisitI8x16Shuffle(OpIndex node) {
  std::array<uint8_t, kSimd128Size> shuffle;
  bool is_swizzle;
  auto view = this->simd_shuffle_view(node);
  CanonicalizeShuffle(view, shuffle.data(), &is_swizzle);
  OpIndex input0 = view.input(0);
  OpIndex input1 = view.input(1);
  Arm64OperandGenerator g(this);

  if (TryCanonicalShuffle(this, node, input0, input1, shuffle)) return;

  // Concat is also lowered with EXT.
  uint8_t offset;
  if (SimdShuffle::TryMatchConcat(shuffle.data(), &offset)) {
    Emit(kArm64S128Extract, g.DefineAsRegister(node), g.UseRegister(input0),
         g.UseRegister(input1), g.UseImmediate(offset));
    return;
  }

  std::array<uint8_t, 2> shuffle64x2;
  int index = 0;
  if (SimdShuffle::TryMatch64x2Shuffle(shuffle.data(), shuffle64x2.data())) {
    if (SimdShuffle::TryMatchSplat<2>(shuffle64x2, &index)) {
      DCHECK(is_swizzle);
      Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL64),
           g.DefineAsRegister(node), g.UseRegister(input0),
           g.UseImmediate(index));
    } else {
      EmitShuffle2<64>(this, node, input0, input1, shuffle64x2);
    }
    return;
  }
  std::array<uint8_t, 4> shuffle32x4;
  uint8_t from = 0;
  uint8_t to = 0;
  if (SimdShuffle::TryMatch32x4Shuffle(shuffle.data(), shuffle32x4.data())) {
    if (SimdShuffle::TryMatchSplat<4>(shuffle32x4, &index)) {
      DCHECK(is_swizzle);
      Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL32),
           g.DefineAsRegister(node), g.UseRegister(input0),
           g.UseImmediate(index));
    } else if (SimdShuffle::TryMatch32x4OneLaneSwizzle(shuffle32x4.data(),
                                                       &from, &to)) {
      if (CanCover(node, input0)) {
        Emit(kArm64S128MoveLane | LaneSizeField::encode(LaneSize::kL32),
             g.DefineSameAsFirst(node), g.UseUniqueRegister(input0),
             g.UseRegister(input0), g.UseImmediate(from), g.UseImmediate(to));
      } else {
        InstructionOperand temp = g.TempSimd128Register();
        Emit(kArm64S128MoveReg, temp, g.UseRegister(input0));
        Emit(kArm64S128MoveLane | LaneSizeField::encode(LaneSize::kL32),
             g.DefineSameAsFirst(node), temp, g.UseRegister(input0),
             g.UseImmediate(from), g.UseImmediate(to));
      }
    } else {
      EmitShuffle4<32>(this, node, input0, input1, shuffle32x4);
    }
    return;
  }

  auto EmitDupAndShuffle = [&, this](InstructionCode shuffle_op, int lanes,
                                     int dup_index) {
    OpIndex dup_input = input0;
    if (dup_index >= lanes) {
      dup_index -= lanes;
      dup_input = input1;
    }
    InstructionOperand dup = g.TempSimd128Register();
    int lane_size = kBitsPerByte * kSimd128Size / lanes;
    Emit(kArm64S128Dup | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
         dup, g.UseRegister(dup_input), g.UseImmediate(dup_index));
    // First need to perform the shuffles with the two original inputs, into a
    // temp register.
    InstructionOperand temp = g.TempSimd128Register();
    Emit(shuffle_op, temp, g.UseRegister(input0), g.UseRegister(input1));
    // Then we need to move the dup result into the top 8 bytes.
    Emit(kArm64S128MoveLane | LaneSizeField::encode(LaneSize::kL64),
         g.DefineSameAsFirst(node), temp, dup, g.UseImmediate(1),
         g.UseImmediate(1));
  };

  std::array<uint8_t, kSimd128HalfSize> bottom_shuffle;
  std::copy_n(shuffle.begin(), kSimd128HalfSize, bottom_shuffle.begin());
  std::optional<InstructionCode> instr_opcode = TryMapCanonicalShuffleToInstr(
      SimdShuffle::TryMatchCanonical(bottom_shuffle));

  std::array<uint8_t, 8> shuffle16x8;
  if (SimdShuffle::TryMatch16x8Shuffle(shuffle.data(), shuffle16x8.data())) {
    if (SimdShuffle::TryMatchSplat<8>(shuffle16x8, &index)) {
      DCHECK(is_swizzle);
      Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL16),
           g.DefineAsRegister(node), g.UseRegister(input0),
           g.UseImmediate(index));
      return;
    }
    if (instr_opcode && IsTopHalfSplat<8>(shuffle16x8, &index)) {
      EmitDupAndShuffle(instr_opcode.value(), 8, index);
      return;
    }
  } else if (SimdShuffle::TryMatchSplat<16>(shuffle.data(), &index)) {
    DCHECK(is_swizzle);
    Emit(kArm64S128Dup | LaneSizeField::encode(LaneSize::kL8),
         g.DefineAsRegister(node), g.UseRegister(input0),
         g.UseImmediate(index));
    return;
  } else if (instr_opcode && IsTopHalfSplat<16>(shuffle, &index)) {
    EmitDupAndShuffle(instr_opcode.value(), 16, index);
    return;
  }

  // Code generator uses vtbl, arrange sources to form a valid lookup table.
  InstructionOperand src0, src1;
  ArrangeShuffleTable(&g, input0, input1, &src0, &src1);
  Emit(kArm64I8x16Shuffle, g.DefineAsRegister(node), src0, src1,
       g.UseImmediate(SimdShuffle::Pack4Lanes(&shuffle[0])),
       g.UseImmediate(SimdShuffle::Pack4Lanes(&shuffle[4])),
       g.UseImmediate(SimdShuffle::Pack4Lanes(&shuffle[8])),
       g.UseImmediate(SimdShuffle::Pack4Lanes(&shuffle[12])));
}

#endif  // V8_ENABLE_SIMD128

#if V8_ENABLE_WEBASSEMBLY
void InstructionSelector::VisitSetStackPointer(OpIndex node) {
  OperandGenerator g(this);
  const SetStackPointerOp& op = Cast<SetStackPointerOp>(node);
  auto input = g.UseRegister(op.value());
  Emit(kArchSetStackPointer, 0, nullptr, 1, &input);
}
#endif  // V8_ENABLE_WEBASSEMBLY

void InstructionSelector::VisitSignExtendWord8ToInt32(OpIndex node) {
  VisitRR(this, kArm64Sxtb32, node);
}

void InstructionSelector::VisitSignExtendWord16ToInt32(OpIndex node) {
  VisitRR(this, kArm64Sxth32, node);
}

void InstructionSelector::VisitSignExtendWord8ToInt64(OpIndex node) {
  VisitRR(this, kArm64Sxtb, node);
}

void InstructionSelector::VisitSignExtendWord16ToInt64(OpIndex node) {
  VisitRR(this, kArm64Sxth, node);
}

void InstructionSelector::VisitSignExtendWord32ToInt64(OpIndex node) {
  VisitRR(this, kArm64Sxtw, node);
}

#if V8_ENABLE_SIMD128
namespace {
void VisitPminOrPmax(InstructionSelector* selector, ArchOpcode opcode,
                     OpIndex node, int lane_size) {
  Arm64OperandGenerator g(selector);
  const Simd128BinopOp& op = selector->Cast<Simd128BinopOp>(node);
  // Need all unique registers because we first compare the two inputs, then
  // we need the inputs to remain unchanged for the bitselect later.
  selector->Emit(opcode | LaneSizeField::encode(LaneSizeFromBits(lane_size)),
                 g.DefineAsRegister(node), g.UseUniqueRegister(op.left()),
                 g.UseUniqueRegister(op.right()));
}
}  // namespace

void InstructionSelector::VisitF16x8Pmin(OpIndex node) {
  VisitPminOrPmax(this, kArm64Pmin, node, 16);
}

void InstructionSelector::VisitF16x8Pmax(OpIndex node) {
  VisitPminOrPmax(this, kArm64Pmax, node, 16);
}

void InstructionSelector::VisitF32x4Pmin(OpIndex node) {
  VisitPminOrPmax(this, kArm64Pmin, node, 32);
}

void InstructionSelector::VisitF32x4Pmax(OpIndex node) {
  VisitPminOrPmax(this, kArm64Pmax, node, 32);
}

void InstructionSelector::VisitF64x2Pmin(OpIndex node) {
  VisitPminOrPmax(this, kArm64Pmin, node, 64);
}

void InstructionSelector::VisitF64x2Pmax(OpIndex node) {
  VisitPminOrPmax(this, kArm64Pmax, node, 64);
}

namespace {
void VisitSignExtendLong(InstructionSelector* selector, ArchOpcode opcode,
                         OpIndex node, int lane_size) {
  InstructionCode code = opcode;
  code |= LaneSizeField::encode(LaneSizeFromBits(lane_size));
  VisitRR(selector, code, node);
}
}  // namespace

void InstructionSelector::VisitI64x2SConvertI32x4Low(OpIndex node) {
  VisitSignExtendLong(this, kArm64Sxtl, node, 64);
}

void InstructionSelector::VisitI64x2SConvertI32x4High(OpIndex node) {
  VisitSignExtendLong(this, kArm64Sxtl2, node, 64);
}

void InstructionSelector::VisitI64x2UConvertI32x4Low(OpIndex node) {
  VisitSignExtendLong(this, kArm64Uxtl, node, 64);
}

void InstructionSelector::VisitI64x2UConvertI32x4High(OpIndex node) {
  VisitSignExtendLong(this, kArm64Uxtl2, node, 64);
}

void InstructionSelector::VisitI32x4SConvertI16x8Low(OpIndex node) {
  VisitSignExtendLong(this, kArm64Sxtl, node, 32);
}

void InstructionSelector::VisitI32x4SConvertI16x8High(OpIndex node) {
  VisitSignExtendLong(this, kArm64Sxtl2, node, 32);
}

void InstructionSelector::VisitI32x4UConvertI16x8Low(OpIndex node) {
  VisitSignExtendLong(this, kArm64Uxtl, node, 32);
}

void InstructionSelector::VisitI32x4UConvertI16x8High(OpIndex node) {
  VisitSignExtendLong(this, kArm64Uxtl2, node, 32);
}

void InstructionSelector::VisitI16x8SConvertI8x16Low(OpIndex node) {
  VisitSignExtendLong(this, kArm64Sxtl, node, 16);
}

void InstructionSelector::VisitI16x8SConvertI8x16High(OpIndex node) {
  VisitSignExtendLong(this, kArm64Sxtl2, node, 16);
}

void InstructionSelector::VisitI16x8UConvertI8x16Low(OpIndex node) {
  VisitSignExtendLong(this, kArm64Uxtl, node, 16);
}

void InstructionSelector::VisitI16x8UConvertI8x16High(OpIndex node) {
  VisitSignExtendLong(this, kArm64Uxtl2, node, 16);
}

void InstructionSelector::VisitI8x16Popcnt(OpIndex node) {
  InstructionCode code = kArm64Cnt;
  code |= LaneSizeField::encode(LaneSize::kL8);
  VisitRR(this, code, node);
}

void InstructionSelector::VisitSimd128LoadPairDeinterleave(OpIndex node) {
  const auto& load = this->Get(node).Cast<Simd128LoadPairDeinterleaveOp>();
  Arm64OperandGenerator g(this);
  InstructionCode opcode = kArm64S128LoadPairDeinterleave;
  opcode |= LaneSizeField::encode(LaneSizeFromBits(load.lane_size()));
  if (load.load_kind.with_trap_handler) {
    opcode |= AccessModeField::encode(kMemoryAccessTrapping);
  }
  OptionalOpIndex first = FindProjection(node, 0);
  OptionalOpIndex second = FindProjection(node, 1);

  InstructionOperand outputs[] = {
      g.DefineAsFixed(first.value(), fp_fixed1),
      g.DefineAsFixed(second.value(), fp_fixed2),
  };

  InstructionOperand inputs[] = {
      EmitAddBeforeLoadOrStore(this, node, &opcode),
      g.TempImmediate(0),
  };
  Emit(opcode, arraysize(outputs), outputs, arraysize(inputs), inputs);
}

#endif  // V8_ENABLE_SIMD128

void InstructionSelector::AddOutputToSelectContinuation(OperandGenerator* g,
                                                        int first_input_index,
                                                        OpIndex node) {
  continuation_outputs_.push_back(g->DefineAsRegister(node));
}

// static
MachineOperatorBuilder::Flags
InstructionSelector::SupportedMachineOperatorFlags() {
  auto flags = MachineOperatorBuilder::kFloat32RoundDown |
               MachineOperatorBuilder::kFloat64RoundDown |
               MachineOperatorBuilder::kFloat32RoundUp |
               MachineOperatorBuilder::kFloat64RoundUp |
               MachineOperatorBuilder::kFloat32RoundTruncate |
               MachineOperatorBuilder::kFloat64RoundTruncate |
               MachineOperatorBuilder::kFloat64RoundTiesAway |
               MachineOperatorBuilder::kFloat32RoundTiesEven |
               MachineOperatorBuilder::kFloat64RoundTiesEven |
               MachineOperatorBuilder::kFloat16MemAccess |
               MachineOperatorBuilder::kFloat16RawBitsConversion |
               MachineOperatorBuilder::kWord32Popcnt |
               MachineOperatorBuilder::kWord64Popcnt |
               MachineOperatorBuilder::kWord32ShiftIsSafe |
               MachineOperatorBuilder::kInt32DivIsSafe |
               MachineOperatorBuilder::kUint32DivIsSafe |
               MachineOperatorBuilder::kWord32ReverseBits |
               MachineOperatorBuilder::kWord64ReverseBits |
               MachineOperatorBuilder::kSatConversionIsSafe |
               MachineOperatorBuilder::kFloat32Select |
               MachineOperatorBuilder::kFloat64Select |
               MachineOperatorBuilder::kFloat64MinMax |
               MachineOperatorBuilder::kWord32Select |
               MachineOperatorBuilder::kWord64Select |
               MachineOperatorBuilder::kLoadStorePairs;
  if (CpuFeatures::IsSupported(FP16)) {
    flags |= MachineOperatorBuilder::kFloat16Arithmetic;
  }
  if (CpuFeatures::IsSupported(CSSC)) {
    flags |=
        MachineOperatorBuilder::kWord32Ctz | MachineOperatorBuilder::kWord64Ctz;
  }
  return flags;
}

// static
MachineOperatorBuilder::AlignmentRequirements
InstructionSelector::AlignmentRequirements() {
  return MachineOperatorBuilder::AlignmentRequirements::
      FullUnalignedAccessSupport();
}

}  // namespace compiler
}  // namespace internal
}  // namespace v8
