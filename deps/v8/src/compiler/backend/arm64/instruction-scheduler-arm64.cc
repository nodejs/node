// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/instruction-scheduler.h"

namespace v8 {
namespace internal {
namespace compiler {

bool InstructionScheduler::SchedulerSupported() { return true; }

ResourceAllocation InstructionScheduler::GetResourceTable() {
  // TODO(sparker) Implement a generic, multi-issue, core in experimental mode.
  constexpr std::array units = std::to_array<ResourceAllocation::TableEntry>({
      {ArchInstResource::kFetch, 1},
      {ArchInstResource::kIntSingle, 1},
      {ArchInstResource::kIntMulti, 1},
      {ArchInstResource::kFP, 1},
      {ArchInstResource::kLoad, 1},
      {ArchInstResource::kStore, 1},
  });
  return ResourceAllocation(units);
}

ArchInstResource InstructionScheduler::GetInstructionResource(
    const Instruction* instr) {
  switch (instr->arch_opcode()) {
    case kArm64Ldr:
    case kArm64Ldrb:
    case kArm64Ldrh:
    case kArm64Ldrsb:
    case kArm64LdrsbW:
    case kArm64Ldrsh:
    case kArm64LdrshW:
    case kArm64Ldrsw:
    case kArm64LdrW:
    case kArm64LdrVb:
    case kArm64LdrVh:
    case kArm64LdrVs:
    case kArm64LdrVd:
    case kArm64LdrVq:
    case kArm64LdrDecompressTaggedSigned:
    case kArm64LdrDecompressTagged:
    case kArm64LdrDecompressProtected:
    case kArm64Word64AtomicLoadUint64:
    case kArm64LdarDecompressTaggedSigned:
    case kArm64LdarDecompressTagged:
    case kArm64LdrDecodeSandboxedPointer:
    case kArm64Peek:
      return ArchInstResource::kLoad;

#ifdef V8_ENABLE_SIMD128
    case kArm64LoadLane:
    case kArm64LoadSplat:
    case kArm64S128LoadPairDeinterleave:
      return ArchInstResource::kLoad;
#endif  // V8_ENABLE_SIMD128

    case kArm64ClaimPoke:
    case kArm64ClaimPokePair:
    case kArm64Poke:
    case kArm64PokePair:
    case kArm64Str:
    case kArm64StrPair:
    case kArm64Strb:
    case kArm64Strh:
    case kArm64StrW:
    case kArm64StrVb:
    case kArm64StrVh:
    case kArm64StrVs:
    case kArm64StrVd:
    case kArm64StrVq:
    case kArm64StrWPair:
    case kArm64StrCompressTagged:
    case kArm64Word64AtomicStoreWord64:
    case kArm64StlrCompressTagged:
    case kArm64StrTrustedPointer:
    case kArm64StrEncodeSandboxedPointer:
    case kArm64DmbIsh:
    case kArm64DsbIsb:
    case kArm64Word64AtomicAddUint64:
    case kArm64Word64AtomicSubUint64:
    case kArm64Word64AtomicAndUint64:
    case kArm64Word64AtomicOrUint64:
    case kArm64Word64AtomicXorUint64:
    case kArm64Word64AtomicExchangeUint64:
    case kArm64Word64AtomicCompareExchangeUint64:
#if V8_ENABLE_WEBASSEMBLY
    case kArm64Cpy:
    case kArm64Set:
#endif  // V8_ENABLE_WEBASSEMBLY
#ifdef V8_ENABLE_SIMD128
    case kArm64StoreLane:
#endif  // V8_ENABLE_SIMD128
      return ArchInstResource::kStore;

#ifdef V8_ENABLE_SIMD128
    case kArm64Ffma:
    case kArm64Ffms:
    case kArm64Pmin:
    case kArm64Pmax:
    case kArm64F64x2ConvertLowI32x4S:
    case kArm64F64x2ConvertLowI32x4U:
    case kArm64F64x2PromoteLowF32x4:
    case kArm64F32x4SConvertI32x4:
    case kArm64F32x4UConvertI32x4:
    case kArm64F32x4DemoteF64x2Zero:
    case kArm64F32x4PromoteLowF16x8:
    case kArm64F16x8SConvertI16x8:
    case kArm64F16x8UConvertI16x8:
    case kArm64F16x8DemoteF32x4Zero:
    case kArm64F16x8DemoteF64x2Zero:
    case kArm64I16x8SConvertF16x8:
    case kArm64I16x8UConvertF16x8:
    case kArm64I64x2BitMask:
    case kArm64I32x4SConvertF32x4:
    case kArm64I16x8Q15MulRSatS:
    case kArm64I16x8BitMask:
    case kArm64I8x16BitMask:
    case kArm64S128Const:
    case kArm64S128Dup:
    case kArm64S128And:
    case kArm64S128Or:
    case kArm64S128Xor:
    case kArm64S128Not:
    case kArm64S128Select:
    case kArm64S128AndNot:
    case kArm64S128OrNot:
    case kArm64S128Rev16:
    case kArm64S128Rev32:
    case kArm64S128Rev64:
    case kArm64S128ZipLeft:
    case kArm64S128ZipRight:
    case kArm64S128UnzipLeft:
    case kArm64S128UnzipRight:
    case kArm64S128TransposeLeft:
    case kArm64S128TransposeRight:
    case kArm64S128LowZipRight:
    case kArm64S128LowUnzipLeft:
    case kArm64S128LowUnzipRight:
    case kArm64Ssra:
    case kArm64Usra:
    case kArm64Shadd:
    case kArm64Uhadd:
    case kArm64S128Tbl1:
    case kArm64I8x16Shuffle:
    case kArm64S128Extract:
    case kArm64S128MoveLane:
    case kArm64S128MoveReg:
    case kArm64V128AnyTrue:
    case kArm64AllTrue:
    case kArm64Sqxtn:
    case kArm64Sqxtn2:
    case kArm64Sqxtun:
    case kArm64Sqxtun2:
    case kArm64Addhn:
    case kArm64Addhn2:
    case kArm64Subhn:
    case kArm64Subhn2:
    case kArm64Sxtl:
    case kArm64Sxtl2:
    case kArm64Uxtl:
    case kArm64Uxtl2:
    case kArm64Sshll:
    case kArm64Sshll2:
    case kArm64Ushll:
    case kArm64Ushll2:
    case kArm64FSplat:
    case kArm64FAbs:
    case kArm64FSqrt:
    case kArm64FNeg:
    case kArm64FExtractLane:
    case kArm64FReplaceLane:
    case kArm64ISplat:
    case kArm64IAbs:
    case kArm64INeg:
    case kArm64IExtractLane:
    case kArm64IReplaceLane:
    case kArm64IShl:
    case kArm64IShll:
    case kArm64IShll2:
    case kArm64IShrS:
    case kArm64IShrU:
    case kArm64SShl:
    case kArm64UShl:
    case kArm64IMul:
    case kArm64I32x4UConvertF32x4:
    case kArm64I32x4BitMask:
    case kArm64I32x4DotI8x16AddS:
    case kArm64I32x4DotI8x16AddU:
    case kArm64IAddv:
    case kArm64IAddp:
    case kArm64IAddpScalar:
    case kArm64FAddp:
    case kArm64FAddpScalar:
    case kArm64I32x4TruncSatF64x2SZero:
    case kArm64I32x4TruncSatF64x2UZero:
    case kArm64S128ExtractNarrow:
    case kArm64IExtractLaneU:
    case kArm64IExtractLaneS:
    case kArm64Mla:
    case kArm64Mls:
    case kArm64FAdd:
    case kArm64FSub:
    case kArm64FMul:
    case kArm64FMulElement:
    case kArm64FDiv:
    case kArm64FMin:
    case kArm64FMax:
    case kArm64FEq:
    case kArm64FNe:
    case kArm64FLt:
    case kArm64FLe:
    case kArm64FGt:
    case kArm64FGe:
    case kArm64IAdd:
    case kArm64ISub:
    case kArm64IEq:
    case kArm64INe:
    case kArm64IGtS:
    case kArm64IGeS:
    case kArm64ILtS:
    case kArm64ILeS:
    case kArm64IMinS:
    case kArm64IMaxS:
    case kArm64IMinU:
    case kArm64IMaxU:
    case kArm64IGtU:
    case kArm64IGeU:
    case kArm64IAddSatS:
    case kArm64ISubSatS:
    case kArm64IAddSatU:
    case kArm64ISubSatU:
    case kArm64RoundingAverageU:
    case kArm64Smlal:
    case kArm64Smlal2:
    case kArm64Sadalp:
    case kArm64Saddlp:
    case kArm64Bcax:
    case kArm64Eor3:
    case kArm64Xar:
    case kArm64Uadalp:
    case kArm64Uaddlp:
    case kArm64Umlal:
    case kArm64Umlal2:
    case kArm64Saddw:
    case kArm64Saddw2:
    case kArm64Uaddw:
    case kArm64Uaddw2:
    case kArm64Saddl:
    case kArm64Saddl2:
    case kArm64Uaddl:
    case kArm64Uaddl2:
    case kArm64Ssubw:
    case kArm64Ssubw2:
    case kArm64Usubw:
    case kArm64Usubw2:
    case kArm64Ssubl:
    case kArm64Ssubl2:
    case kArm64Usubl:
    case kArm64Usubl2:
#endif  // V8_ENABLE_SIMD128
    // TODO(sparker): Use separate opcodes for SIMD and scalar.
    case kArm64Smull:
    case kArm64Smull2:
    case kArm64Umull:
    case kArm64Umull2:
      return ArchInstResource::kFP;

    case kArm64Claim:
    case kArm64TestAndBranch32:
    case kArm64TestAndBranch:
    case kArm64CompareAndBranch32:
    case kArm64CompareAndBranch:
    case kArm64Add:
    case kArm64Add32:
    case kArm64And:
    case kArm64And32:
    case kArm64Bic:
    case kArm64Bic32:
    case kArm64Clz:
    case kArm64Clz32:
    case kArm64Cmp:
    case kArm64Cmp32:
    case kArm64Cmn:
    case kArm64Cmn32:
    case kArm64Cnt:
    case kArm64Cnt32:
    case kArm64Cnt64:
    case kArm64Ctz:
    case kArm64Ctz32:
    case kArm64Tst:
    case kArm64Tst32:
    case kArm64Or:
    case kArm64Or32:
    case kArm64Orn:
    case kArm64Orn32:
    case kArm64Eor:
    case kArm64Eor32:
    case kArm64Eon:
    case kArm64Eon32:
    case kArm64Sub:
    case kArm64Sub32:
    case kArm64Not:
    case kArm64Not32:
    case kArm64Lsl:
    case kArm64Lsl32:
    case kArm64Lsr:
    case kArm64Lsr32:
    case kArm64Asr:
    case kArm64Asr32:
    case kArm64Ror:
    case kArm64Ror32:
    case kArm64Mov32:
    case kArm64Sxtb32:
    case kArm64Sxth32:
    case kArm64Sxtb:
    case kArm64Sxth:
    case kArm64Sxtw:
    case kArm64Sbfx:
    case kArm64Sbfx32:
    case kArm64Ubfx:
    case kArm64Ubfx32:
    case kArm64Ubfiz:
    case kArm64Ubfiz32:
    case kArm64Sbfiz:
    case kArm64Bfi:
    case kArm64Rbit:
    case kArm64Rbit32:
    case kArm64Rev:
    case kArm64Rev32:
    case kArm64Smax32:
    case kArm64Smax64:
    case kArm64Smin32:
    case kArm64Smin64:
    case kArm64Umax32:
    case kArm64Umax64:
    case kArm64Umin32:
    case kArm64Umin64:
#define CASE(Name) case k##Name:
      COMMON_ARCH_OPCODE_LIST(CASE)
#undef CASE
      return ArchInstResource::kIntSingle;

    case kArm64Mul:
    case kArm64Mul32:
    case kArm64Madd:
    case kArm64Madd32:
    case kArm64Msub:
    case kArm64Msub32:
    case kArm64Smulh:
    case kArm64Umulh:
    case kArm64Mneg:
    case kArm64Mneg32:
    case kArm64Idiv:
    case kArm64Idiv32:
    case kArm64Udiv:
    case kArm64Udiv32:
    case kArm64Imod:
    case kArm64Imod32:
    case kArm64Umod:
    case kArm64Umod32:
    case kArm64Add64_3:
    case kArm64Add128:
    case kArm64Sub128:
      return ArchInstResource::kIntMulti;

    case kArm64Float16RoundDown:
    case kArm64Float16RoundUp:
    case kArm64Float16RoundTruncate:
    case kArm64Float16RoundTiesEven:
    case kArm64Float32Move:
    case kArm64Float32MoveU32:
    case kArm64Float32Cmp:
    case kArm64Float32Add:
    case kArm64Float32Sub:
    case kArm64Float32Mul:
    case kArm64Float32Div:
    case kArm64Float32Abs:
    case kArm64Float32Abd:
    case kArm64Float32Neg:
    case kArm64Float32Sqrt:
    case kArm64Float32Fnmul:
    case kArm64Float32RoundDown:
    case kArm64Float32Max:
    case kArm64Float32Min:
    case kArm64Float64Cmp:
    case kArm64Float64Add:
    case kArm64Float64Sub:
    case kArm64Float64Mul:
    case kArm64Float64Div:
    case kArm64Float64Mod:
    case kArm64Float64Max:
    case kArm64Float64Min:
    case kArm64Float64Abs:
    case kArm64Float64Abd:
    case kArm64Float64Neg:
    case kArm64Float64Sqrt:
    case kArm64Float64Fnmul:
    case kArm64Float64RoundDown:
    case kArm64Float32RoundUp:
    case kArm64Float64RoundUp:
    case kArm64Float64RoundTiesAway:
    case kArm64Float32RoundTruncate:
    case kArm64Float64RoundTruncate:
    case kArm64Float32RoundTiesEven:
    case kArm64Float64RoundTiesEven:
    case kArm64Float64SilenceNaN:
    case kArm64Float16ToFloat32:
    case kArm64Float32ToFloat16:
    case kArm64Float32ToFloat64:
    case kArm64Float64ToFloat32:
    case kArm64Float64ToFloat16RawBits:
    case kArm64Float16RawBitsToFloat64:
    case kArm64Float32ToInt32:
    case kArm64Float64ToInt32:
    case kArm64Float32ToUint32:
    case kArm64Float64ToUint32:
    case kArm64Float32ToInt64:
    case kArm64Float64ToInt64:
    case kArm64Float32ToUint64:
    case kArm64Float64ToUint64:
    case kArm64Int32ToFloat32:
    case kArm64Int32ToFloat64:
    case kArm64Int64ToFloat32:
    case kArm64Int64ToFloat64:
    case kArm64Uint32ToFloat32:
    case kArm64Uint32ToFloat64:
    case kArm64Uint64ToFloat32:
    case kArm64Uint64ToFloat64:
    case kArm64Float64ExtractLowWord32:
    case kArm64Float64ExtractHighWord32:
    case kArm64Float64InsertLowWord32:
    case kArm64Float64InsertHighWord32:
    case kArm64Float64Move:
    case kArm64Float64MoveU64:
    case kArm64U64MoveFloat64:
      return ArchInstResource::kFP;
  }
  UNREACHABLE();
}

int InstructionScheduler::GetTargetInstructionFlags(
    const Instruction* instr) const {
  switch (instr->arch_opcode()) {
    case kArm64Add:
    case kArm64Add32:
    case kArm64Add64_3:
    case kArm64Add128:
    case kArm64Sub128:
    case kArm64And:
    case kArm64And32:
    case kArm64Bic:
    case kArm64Bic32:
    case kArm64Clz:
    case kArm64Clz32:
    case kArm64Ctz:
    case kArm64Ctz32:
    case kArm64Cmp:
    case kArm64Cmp32:
    case kArm64Cmn:
    case kArm64Cmn32:
    case kArm64Cnt:
    case kArm64Cnt32:
    case kArm64Cnt64:
    case kArm64Tst:
    case kArm64Tst32:
    case kArm64Or:
    case kArm64Or32:
    case kArm64Orn:
    case kArm64Orn32:
    case kArm64Eor:
    case kArm64Eor32:
    case kArm64Eon:
    case kArm64Eon32:
    case kArm64Sub:
    case kArm64Sub32:
    case kArm64Mul:
    case kArm64Mul32:
    case kArm64Smulh:
    case kArm64Smull:
    case kArm64Smull2:
    case kArm64Umulh:
    case kArm64Umull:
    case kArm64Umull2:
    case kArm64Madd:
    case kArm64Madd32:
    case kArm64Msub:
    case kArm64Msub32:
    case kArm64Mneg:
    case kArm64Mneg32:
    case kArm64Idiv:
    case kArm64Idiv32:
    case kArm64Udiv:
    case kArm64Udiv32:
    case kArm64Imod:
    case kArm64Imod32:
    case kArm64Umod:
    case kArm64Umod32:
    case kArm64Not:
    case kArm64Not32:
    case kArm64Lsl:
    case kArm64Lsl32:
    case kArm64Lsr:
    case kArm64Lsr32:
    case kArm64Asr:
    case kArm64Asr32:
    case kArm64Ror:
    case kArm64Ror32:
    case kArm64Mov32:
    case kArm64Sxtb:
    case kArm64Sxtb32:
    case kArm64Sxth:
    case kArm64Sxth32:
    case kArm64Sxtw:
    case kArm64Sbfx:
    case kArm64Sbfx32:
    case kArm64Ubfx:
    case kArm64Ubfx32:
    case kArm64Ubfiz:
    case kArm64Ubfiz32:
    case kArm64Sbfiz:
    case kArm64Bfi:
    case kArm64Rbit:
    case kArm64Rbit32:
    case kArm64Rev:
    case kArm64Rev32:
    case kArm64Smax32:
    case kArm64Smax64:
    case kArm64Smin32:
    case kArm64Smin64:
    case kArm64Umax32:
    case kArm64Umax64:
    case kArm64Umin32:
    case kArm64Umin64:
    case kArm64Float16RoundDown:
    case kArm64Float16RoundTiesEven:
    case kArm64Float16RoundTruncate:
    case kArm64Float16RoundUp:
    case kArm64Float32Move:
    case kArm64Float32MoveU32:
    case kArm64Float32Cmp:
    case kArm64Float32Add:
    case kArm64Float32Sub:
    case kArm64Float32Mul:
    case kArm64Float32Div:
    case kArm64Float32Abs:
    case kArm64Float32Abd:
    case kArm64Float32Neg:
    case kArm64Float32Sqrt:
    case kArm64Float32Fnmul:
    case kArm64Float32RoundDown:
    case kArm64Float32Max:
    case kArm64Float32Min:
    case kArm64Float64Cmp:
    case kArm64Float64Add:
    case kArm64Float64Sub:
    case kArm64Float64Mul:
    case kArm64Float64Div:
    case kArm64Float64Max:
    case kArm64Float64Min:
    case kArm64Float64Abs:
    case kArm64Float64Abd:
    case kArm64Float64Neg:
    case kArm64Float64Sqrt:
    case kArm64Float64Fnmul:
    case kArm64Float64RoundDown:
    case kArm64Float64RoundTiesAway:
    case kArm64Float64RoundTruncate:
    case kArm64Float64RoundTiesEven:
    case kArm64Float64RoundUp:
    case kArm64Float32RoundTiesEven:
    case kArm64Float32RoundTruncate:
    case kArm64Float32RoundUp:
    case kArm64Float16ToFloat32:
    case kArm64Float32ToFloat16:
    case kArm64Float32ToFloat64:
    case kArm64Float64ToFloat32:
    case kArm64Float64ToFloat16RawBits:
    case kArm64Float16RawBitsToFloat64:
    case kArm64Float32ToInt32:
    case kArm64Float64ToInt32:
    case kArm64Float32ToUint32:
    case kArm64Float64ToUint32:
    case kArm64Float32ToInt64:
    case kArm64Float64ToInt64:
    case kArm64Float32ToUint64:
    case kArm64Float64ToUint64:
    case kArm64Int32ToFloat32:
    case kArm64Int32ToFloat64:
    case kArm64Int64ToFloat32:
    case kArm64Int64ToFloat64:
    case kArm64Uint32ToFloat32:
    case kArm64Uint32ToFloat64:
    case kArm64Uint64ToFloat32:
    case kArm64Uint64ToFloat64:
    case kArm64Float64ExtractLowWord32:
    case kArm64Float64ExtractHighWord32:
    case kArm64Float64InsertLowWord32:
    case kArm64Float64InsertHighWord32:
    case kArm64Float64MoveU64:
    case kArm64Float64Move:
    case kArm64U64MoveFloat64:
    case kArm64Float64SilenceNaN:
#ifdef V8_ENABLE_SIMD128
    case kArm64Sadalp:
    case kArm64Saddlp:
    case kArm64Uadalp:
    case kArm64Uaddlp:
    case kArm64Smlal:
    case kArm64Smlal2:
    case kArm64Umlal:
    case kArm64Umlal2:
    case kArm64Saddw:
    case kArm64Saddw2:
    case kArm64Uaddw:
    case kArm64Uaddw2:
    case kArm64Saddl:
    case kArm64Saddl2:
    case kArm64Uaddl:
    case kArm64Uaddl2:
    case kArm64Ssubw:
    case kArm64Ssubw2:
    case kArm64Usubw:
    case kArm64Usubw2:
    case kArm64Ssubl:
    case kArm64Ssubl2:
    case kArm64Usubl:
    case kArm64Usubl2:
    case kArm64FAdd:
    case kArm64FSub:
    case kArm64FMul:
    case kArm64FMulElement:
    case kArm64FDiv:
    case kArm64FMin:
    case kArm64FMax:
    case kArm64FEq:
    case kArm64FNe:
    case kArm64FLt:
    case kArm64FLe:
    case kArm64FGt:
    case kArm64FGe:
    case kArm64FExtractLane:
    case kArm64FReplaceLane:
    case kArm64FSplat:
    case kArm64FAbs:
    case kArm64FNeg:
    case kArm64FSqrt:
    case kArm64Ffma:
    case kArm64Ffms:
    case kArm64Pmin:
    case kArm64Pmax:
    case kArm64F64x2ConvertLowI32x4S:
    case kArm64F64x2ConvertLowI32x4U:
    case kArm64F64x2PromoteLowF32x4:
    case kArm64F32x4SConvertI32x4:
    case kArm64F32x4UConvertI32x4:
    case kArm64F32x4DemoteF64x2Zero:
    case kArm64F32x4PromoteLowF16x8:
    case kArm64F16x8SConvertI16x8:
    case kArm64F16x8UConvertI16x8:
    case kArm64F16x8DemoteF32x4Zero:
    case kArm64F16x8DemoteF64x2Zero:
    case kArm64I16x8SConvertF16x8:
    case kArm64I16x8UConvertF16x8:
    case kArm64IExtractLane:
    case kArm64IReplaceLane:
    case kArm64ISplat:
    case kArm64IAbs:
    case kArm64INeg:
    case kArm64Mla:
    case kArm64Mls:
    case kArm64IShll:
    case kArm64IShll2:
    case kArm64IShl:
    case kArm64IShrS:
    case kArm64IShrU:
    case kArm64SShl:
    case kArm64UShl:
    case kArm64IMul:
    case kArm64I64x2BitMask:
    case kArm64I32x4SConvertF32x4:
    case kArm64Sqxtn:
    case kArm64Sqxtn2:
    case kArm64Sqxtun:
    case kArm64Sqxtun2:
    case kArm64Addhn:
    case kArm64Addhn2:
    case kArm64Subhn:
    case kArm64Subhn2:
    case kArm64Sxtl:
    case kArm64Sxtl2:
    case kArm64Uxtl:
    case kArm64Uxtl2:
    case kArm64Sshll:
    case kArm64Sshll2:
    case kArm64Ushll:
    case kArm64Ushll2:
    case kArm64I32x4UConvertF32x4:
    case kArm64I32x4BitMask:
    case kArm64I32x4DotI8x16AddS:
    case kArm64I32x4DotI8x16AddU:
    case kArm64IAddv:
    case kArm64IAddp:
    case kArm64IAddpScalar:
    case kArm64FAddp:
    case kArm64FAddpScalar:
    case kArm64I32x4TruncSatF64x2SZero:
    case kArm64I32x4TruncSatF64x2UZero:
    case kArm64IExtractLaneU:
    case kArm64IExtractLaneS:
    case kArm64I16x8Q15MulRSatS:
    case kArm64I16x8BitMask:
    case kArm64I8x16BitMask:
    case kArm64S128Const:
    case kArm64S128Dup:
    case kArm64S128And:
    case kArm64S128Or:
    case kArm64S128Xor:
    case kArm64S128Not:
    case kArm64S128Select:
    case kArm64S128AndNot:
    case kArm64S128OrNot:
    case kArm64S128Rev16:
    case kArm64S128Rev32:
    case kArm64S128Rev64:
    case kArm64S128ZipLeft:
    case kArm64S128ZipRight:
    case kArm64S128UnzipLeft:
    case kArm64S128UnzipRight:
    case kArm64S128TransposeLeft:
    case kArm64S128TransposeRight:
    case kArm64S128LowZipRight:
    case kArm64S128LowUnzipLeft:
    case kArm64S128LowUnzipRight:
    case kArm64Ssra:
    case kArm64Usra:
    case kArm64Shadd:
    case kArm64Uhadd:
    case kArm64S128MoveLane:
    case kArm64S128MoveReg:
    case kArm64S128Tbl1:
    case kArm64I8x16Shuffle:
    case kArm64S128Extract:
    case kArm64S128ExtractNarrow:
    case kArm64V128AnyTrue:
    case kArm64AllTrue:
    case kArm64RoundingAverageU:
    case kArm64IAdd:
    case kArm64ISub:
    case kArm64IEq:
    case kArm64INe:
    case kArm64IGtS:
    case kArm64IGeS:
    case kArm64ILtS:
    case kArm64ILeS:
    case kArm64IMinS:
    case kArm64IMaxS:
    case kArm64IMinU:
    case kArm64IMaxU:
    case kArm64IGtU:
    case kArm64IGeU:
    case kArm64IAddSatS:
    case kArm64ISubSatS:
    case kArm64IAddSatU:
    case kArm64ISubSatU:
    case kArm64Bcax:
    case kArm64Eor3:
    case kArm64Xar:
#endif  // V8_ENABLE_SIMD128
    case kArm64TestAndBranch32:
    case kArm64TestAndBranch:
    case kArm64CompareAndBranch32:
    case kArm64CompareAndBranch:
      return kNoOpcodeFlags;

    case kArm64Ldr:
    case kArm64Ldrb:
    case kArm64Ldrh:
    case kArm64Ldrsb:
    case kArm64LdrsbW:
    case kArm64Ldrsh:
    case kArm64LdrshW:
    case kArm64Ldrsw:
    case kArm64LdrW:
    case kArm64LdrVb:
    case kArm64LdrVh:
    case kArm64LdrVs:
    case kArm64LdrVd:
    case kArm64LdrVq:
    case kArm64LdrDecompressTaggedSigned:
    case kArm64LdrDecompressTagged:
    case kArm64LdrDecompressProtected:
    case kArm64LdarDecompressTaggedSigned:
    case kArm64LdarDecompressTagged:
    case kArm64LdrDecodeSandboxedPointer:
    case kArm64Peek:
#if V8_ENABLE_SIMD128
    case kArm64LoadSplat:
    case kArm64LoadLane:
    case kArm64S128LoadPairDeinterleave:
#endif  // V8_ENABLE_SIMD128
      return kIsLoadOperation;

    case kArm64Claim:
    case kArm64ClaimPoke:
    case kArm64ClaimPokePair:
    case kArm64Poke:
    case kArm64PokePair:
    case kArm64StrVb:
    case kArm64StrVh:
    case kArm64StrVs:
    case kArm64StrVd:
    case kArm64StrVq:
    case kArm64Strb:
    case kArm64Strh:
    case kArm64StrW:
    case kArm64StrWPair:
    case kArm64Str:
    case kArm64StrPair:
    case kArm64StrCompressTagged:
    case kArm64StlrCompressTagged:
    case kArm64StrTrustedPointer:
    case kArm64StrEncodeSandboxedPointer:
    case kArm64DmbIsh:
    case kArm64DsbIsb:
    case kArm64Float64Mod:
#if V8_ENABLE_WEBASSEMBLY
    case kArm64Cpy:
    case kArm64Set:
#endif  // V8_ENABLE_WEBASSEMBLY

#ifdef V8_ENABLE_SIMD128
    case kArm64StoreLane:
#endif  // V8_ENABLE_SIMD128
      return kHasSideEffect;

    case kArm64Word64AtomicLoadUint64:
      return kIsLoadOperation;

    case kArm64Word64AtomicStoreWord64:
    case kArm64Word64AtomicAddUint64:
    case kArm64Word64AtomicSubUint64:
    case kArm64Word64AtomicAndUint64:
    case kArm64Word64AtomicOrUint64:
    case kArm64Word64AtomicXorUint64:
    case kArm64Word64AtomicExchangeUint64:
    case kArm64Word64AtomicCompareExchangeUint64:
      return kHasSideEffect;

#define CASE(Name) case k##Name:
      COMMON_ARCH_OPCODE_LIST(CASE)
#undef CASE
      // Already covered in architecture independent code.
      UNREACHABLE();
  }

  UNREACHABLE();
}

int InstructionScheduler::GetInstructionLatency(const Instruction* instr) {
  // Approximate the latencies of a modern (~2026) Cortex-A core.
  constexpr int kDefaultScalarLatency = 1;
  constexpr int kLongScalarLatency = 3;
  constexpr int kVeryLongScalarLatency = 12;
  constexpr int kScalarModLatency = kVeryLongScalarLatency + kLongScalarLatency;
  constexpr int kScalarLoadLatency = 4;

  constexpr int kDefaultScalarFPLatency = 3;
  constexpr int kLongScalarFPLatency = 4;
  constexpr int kScalarFPConversionLatency = 4;
  constexpr int kCheckedScalarFPConversionLatency = 6;
  constexpr int kVeryLongScalarFPLatency = 12;

#ifdef V8_ENABLE_SIMD128
  constexpr int kDefaultSimdLatency = 2;
  constexpr int kSimdExtractLatency = 3;
  constexpr int kSimdMultiplyLatency = 4;
  constexpr int kSimdReductionLatency = 4;
  constexpr int kSimdConversionLatency = 3;
  constexpr int kSimdConversionChainLatency = 4;
  constexpr int kSimdPseudoMinMaxLatency = 4;
  constexpr int kSimdBooleanReductionLatency = 6;
  constexpr int kLongSimdLatency = 6;
  constexpr int kVeryLongSimdLatency = 12;
#endif  // V8_ENABLE_SIMD128
  constexpr int kSimdLoadLatency = 4;

  switch (instr->arch_opcode()) {
    case kArm64Mul:
    case kArm64Mul32:
    case kArm64Madd:
    case kArm64Madd32:
    case kArm64Msub:
    case kArm64Msub32:
    case kArm64Mneg:
    case kArm64Mneg32:
    case kArm64Smulh:
    case kArm64Umulh:
      return kLongScalarLatency;

    case kArm64Idiv:
    case kArm64Idiv32:
    case kArm64Udiv:
    case kArm64Udiv32:
      return kVeryLongScalarLatency;

    // Integer mod lowers to a div followed by a dependent msub.
    case kArm64Imod:
    case kArm64Imod32:
    case kArm64Umod:
    case kArm64Umod32:
      return kScalarModLatency;

    case kArm64Smull:
    case kArm64Umull:
      if (instr->InputAt(0)->IsRegister()) return kLongScalarLatency;
#ifdef V8_ENABLE_SIMD128
      return kSimdMultiplyLatency;
#else
      return kLongScalarLatency;
#endif  // V8_ENABLE_SIMD128

#ifdef V8_ENABLE_SIMD128
    case kArm64Smull2:
    case kArm64Umull2:
      return kSimdMultiplyLatency;
#endif  // V8_ENABLE_SIMD128

    case kArm64Float16RoundDown:
    case kArm64Float16RoundUp:
    case kArm64Float16RoundTruncate:
    case kArm64Float16RoundTiesEven:
    case kArm64Float32Move:
    case kArm64Float32MoveU32:
    case kArm64Float32Cmp:
    case kArm64Float32Add:
    case kArm64Float32Sub:
    case kArm64Float32Abs:
    case kArm64Float32Abd:
    case kArm64Float32Neg:
    case kArm64Float32RoundDown:
    case kArm64Float32Max:
    case kArm64Float32Min:
    case kArm64Float64Cmp:
    case kArm64Float64Add:
    case kArm64Float64Sub:
    case kArm64Float64Max:
    case kArm64Float64Min:
    case kArm64Float64Abs:
    case kArm64Float64Abd:
    case kArm64Float64Neg:
    case kArm64Float64RoundDown:
    case kArm64Float32RoundUp:
    case kArm64Float64RoundUp:
    case kArm64Float64RoundTiesAway:
    case kArm64Float32RoundTruncate:
    case kArm64Float64RoundTruncate:
    case kArm64Float32RoundTiesEven:
    case kArm64Float64RoundTiesEven:
    case kArm64Float64SilenceNaN:
    case kArm64Float16ToFloat32:
    case kArm64Float32ToFloat16:
    case kArm64Float32ToFloat64:
    case kArm64Float64ToFloat32:
    case kArm64Float64ExtractLowWord32:
    case kArm64Float64ExtractHighWord32:
    case kArm64Float64InsertLowWord32:
    case kArm64Float64InsertHighWord32:
    case kArm64Float64Move:
    case kArm64Float64MoveU64:
    case kArm64U64MoveFloat64:
      return kDefaultScalarFPLatency;

    case kArm64Float64ToFloat16RawBits:
    case kArm64Float16RawBitsToFloat64:
    case kArm64Float32ToInt32:
    case kArm64Float64ToInt32:
    case kArm64Float32ToUint32:
    case kArm64Float64ToUint32:
    case kArm64Float32ToInt64:
    case kArm64Float64ToInt64:
    case kArm64Float32ToUint64:
    case kArm64Float64ToUint64:
    case kArm64Int32ToFloat32:
    case kArm64Int32ToFloat64:
    case kArm64Int64ToFloat32:
    case kArm64Int64ToFloat64:
    case kArm64Uint32ToFloat32:
    case kArm64Uint32ToFloat64:
    case kArm64Uint64ToFloat32:
    case kArm64Uint64ToFloat64:
      // Some FP/int conversions emit overflow checks or overflow fixups after
      // the conversion. Cost those as a short dependent chain.
      return instr->OutputCount() > 1 || instr->misc()
                 ? kCheckedScalarFPConversionLatency
                 : kScalarFPConversionLatency;

    case kArm64Float32Mul:
    case kArm64Float32Fnmul:
    case kArm64Float64Mul:
    case kArm64Float64Fnmul:
      return kLongScalarFPLatency;

    case kArm64Float32Div:
    case kArm64Float64Div:
    case kArm64Float32Sqrt:
    case kArm64Float64Sqrt:
      return kVeryLongScalarFPLatency;

    // Float64Mod calls the C++ helper sequence rather than emitting one FP
    // arithmetic instruction.
    case kArm64Float64Mod:
      return kVeryLongScalarFPLatency;

#ifdef V8_ENABLE_SIMD128
    case kArm64S128Const:
    case kArm64S128And:
    case kArm64S128Or:
    case kArm64S128Xor:
    case kArm64S128Not:
    case kArm64S128Select:
    case kArm64S128AndNot:
    case kArm64S128OrNot:
    case kArm64S128Dup:
    case kArm64S128Rev16:
    case kArm64S128Rev32:
    case kArm64S128Rev64:
    case kArm64S128ZipLeft:
    case kArm64S128ZipRight:
    case kArm64S128UnzipLeft:
    case kArm64S128UnzipRight:
    case kArm64S128TransposeLeft:
    case kArm64S128TransposeRight:
    case kArm64S128LowZipRight:
    case kArm64S128LowUnzipLeft:
    case kArm64S128LowUnzipRight:
    case kArm64Ssra:
    case kArm64Usra:
    case kArm64Shadd:
    case kArm64Uhadd:
    case kArm64S128ExtractNarrow:
    case kArm64S128MoveLane:
    case kArm64S128MoveReg:
    case kArm64Addhn:
    case kArm64Addhn2:
    case kArm64Subhn:
    case kArm64Subhn2:
    case kArm64Sxtl:
    case kArm64Sxtl2:
    case kArm64Uxtl:
    case kArm64Uxtl2:
    case kArm64Sshll:
    case kArm64Sshll2:
    case kArm64Ushll:
    case kArm64Ushll2:
    case kArm64FSplat:
    case kArm64FAbs:
    case kArm64FNeg:
    case kArm64ISplat:
    case kArm64IAbs:
    case kArm64INeg:
    case kArm64IShl:
    case kArm64IShll:
    case kArm64IShll2:
    case kArm64IShrS:
    case kArm64IShrU:
    case kArm64SShl:
    case kArm64UShl:
    case kArm64FAdd:
    case kArm64FSub:
    case kArm64FMin:
    case kArm64FMax:
    case kArm64FEq:
    case kArm64FNe:
    case kArm64FLt:
    case kArm64FLe:
    case kArm64FGt:
    case kArm64FGe:
    case kArm64IAdd:
    case kArm64ISub:
    case kArm64IEq:
    case kArm64INe:
    case kArm64IGtS:
    case kArm64IGeS:
    case kArm64ILtS:
    case kArm64ILeS:
    case kArm64IMinS:
    case kArm64IMaxS:
    case kArm64IMinU:
    case kArm64IMaxU:
    case kArm64IGtU:
    case kArm64IGeU:
    case kArm64IAddSatS:
    case kArm64ISubSatS:
    case kArm64IAddSatU:
    case kArm64ISubSatU:
    case kArm64RoundingAverageU:
    case kArm64Saddw:
    case kArm64Saddw2:
    case kArm64Uaddw:
    case kArm64Uaddw2:
    case kArm64Saddl:
    case kArm64Saddl2:
    case kArm64Uaddl:
    case kArm64Uaddl2:
    case kArm64Ssubw:
    case kArm64Ssubw2:
    case kArm64Usubw:
    case kArm64Usubw2:
    case kArm64Ssubl:
    case kArm64Ssubl2:
    case kArm64Usubl:
    case kArm64Usubl2:
    case kArm64Bcax:
    case kArm64Eor3:
    case kArm64Xar:
    case kArm64S128Tbl1:
      return kDefaultSimdLatency;

    // pmin/pmax lower to compare plus bitselect.
    case kArm64Pmin:
    case kArm64Pmax:
      return kSimdPseudoMinMaxLatency;

    case kArm64S128Extract:
    case kArm64FExtractLane:
    case kArm64FReplaceLane:
    case kArm64IExtractLane:
    case kArm64IExtractLaneU:
    case kArm64IExtractLaneS:
    case kArm64IReplaceLane:
      return kSimdExtractLatency;

    case kArm64IMul:
    case kArm64I16x8Q15MulRSatS:
    case kArm64FMul:
    case kArm64FMulElement:
    case kArm64Ffma:
    case kArm64Ffms:
    case kArm64Smlal:
    case kArm64Smlal2:
    case kArm64Umlal:
    case kArm64Umlal2:
    case kArm64Mla:
    case kArm64Mls:
    case kArm64I32x4DotI8x16AddS:
    case kArm64I32x4DotI8x16AddU:
      return kSimdMultiplyLatency;

    case kArm64IAddv:
    case kArm64IAddp:
    case kArm64IAddpScalar:
    case kArm64FAddp:
    case kArm64FAddpScalar:
    case kArm64Sadalp:
    case kArm64Saddlp:
    case kArm64Uadalp:
    case kArm64Uaddlp:
      return kSimdReductionLatency;

    // These boolean reductions emit a reduction, scalar move, compare and set.
    case kArm64V128AnyTrue:
    case kArm64AllTrue:
      return kSimdBooleanReductionLatency;

    case kArm64F16x8SConvertI16x8:
    case kArm64F16x8UConvertI16x8:
    case kArm64I16x8UConvertF16x8:
    case kArm64I16x8SConvertF16x8:
    case kArm64F16x8DemoteF32x4Zero:
    case kArm64F32x4PromoteLowF16x8:
    case kArm64F64x2PromoteLowF32x4:
    case kArm64F32x4SConvertI32x4:
    case kArm64F32x4UConvertI32x4:
    case kArm64F32x4DemoteF64x2Zero:
    case kArm64I32x4SConvertF32x4:
    case kArm64I32x4UConvertF32x4:
    case kArm64Sqxtn:
    case kArm64Sqxtn2:
    case kArm64Sqxtun:
    case kArm64Sqxtun2:
      return kSimdConversionLatency;

    // These widen/narrow around the conversion, forming a short dependent
    // sequence instead of a single conversion instruction.
    case kArm64F64x2ConvertLowI32x4S:
    case kArm64F64x2ConvertLowI32x4U:
      return kSimdConversionChainLatency;

    case kArm64I32x4TruncSatF64x2SZero:
    case kArm64I32x4TruncSatF64x2UZero:
    case kArm64F16x8DemoteF64x2Zero:
    case kArm64I32x4BitMask:
    case kArm64I64x2BitMask:
    case kArm64I8x16Shuffle:
      return kLongSimdLatency;

    case kArm64FSqrt:
    case kArm64FDiv:
      return kVeryLongSimdLatency;

    // These are lowered, in the macroassembler, to several instructions.
    case kArm64I16x8BitMask:
    case kArm64I8x16BitMask:
      return kVeryLongSimdLatency;

    case kArm64LoadSplat:
    case kArm64LoadLane:
      return kSimdLoadLatency + 1;
    case kArm64S128LoadPairDeinterleave:
      return kSimdLoadLatency + 3;
#endif  // V8_ENABLE_SIMD128

    case kArm64Ldr:
    case kArm64Ldrb:
    case kArm64Ldrh:
    case kArm64Ldrsb:
    case kArm64LdrsbW:
    case kArm64Ldrsh:
    case kArm64LdrshW:
    case kArm64Ldrsw:
    case kArm64LdrW:
    case kArm64LdrDecompressTaggedSigned:
    case kArm64LdrDecompressTagged:
    case kArm64LdrDecompressProtected:
    case kArm64LdarDecompressTaggedSigned:
    case kArm64LdarDecompressTagged:
    case kArm64LdrDecodeSandboxedPointer:
    case kArm64Peek:
      return kScalarLoadLatency;

    case kArm64LdrVb:
    case kArm64LdrVh:
    case kArm64LdrVs:
    case kArm64LdrVd:
    case kArm64LdrVq:
      return kSimdLoadLatency;

    default:
      return kDefaultScalarLatency;
  }
}

}  // namespace compiler
}  // namespace internal
}  // namespace v8
