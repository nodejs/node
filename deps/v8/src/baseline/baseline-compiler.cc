// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/baseline/baseline-compiler.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <limits>
#include <optional>
#include <type_traits>

#include "src/base/bits.h"
#include "src/base/logging.h"
#include "src/base/numerics/clamped_math.h"
#include "src/base/strong-alias.h"
#include "src/baseline/baseline-assembler-inl.h"
#include "src/baseline/baseline-assembler.h"
#include "src/builtins/builtins-constructor.h"
#include "src/builtins/builtins-descriptors.h"
#include "src/builtins/builtins.h"
#include "src/codegen/assembler.h"
#include "src/codegen/compiler.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/macro-assembler-inl.h"
#include "src/common/globals.h"
#include "src/execution/frame-constants.h"
#include "src/execution/local-isolate-inl.h"
#include "src/heap/local-factory-inl.h"
#include "src/heap/local-heap-inl.h"
#include "src/interpreter/bytecode-array-iterator.h"
#include "src/interpreter/bytecode-flags-and-tokens.h"
#include "src/logging/runtime-call-stats-scope.h"
#include "src/objects/code.h"
#include "src/objects/heap-object.h"
#include "src/objects/instance-type.h"
#include "src/objects/literal-objects-inl.h"
#include "src/objects/shared-function-info-inl.h"
#include "src/roots/roots.h"
#include "src/roots/static-roots.h"

#if V8_TARGET_ARCH_X64
#include "src/baseline/x64/baseline-compiler-x64-inl.h"
#elif V8_TARGET_ARCH_ARM64
#include "src/baseline/arm64/baseline-compiler-arm64-inl.h"
#elif V8_TARGET_ARCH_IA32
#include "src/baseline/ia32/baseline-compiler-ia32-inl.h"
#elif V8_TARGET_ARCH_ARM
#include "src/baseline/arm/baseline-compiler-arm-inl.h"
#elif V8_TARGET_ARCH_PPC64
#include "src/baseline/ppc/baseline-compiler-ppc-inl.h"
#elif V8_TARGET_ARCH_S390X
#include "src/baseline/s390/baseline-compiler-s390-inl.h"
#elif V8_TARGET_ARCH_RISCV64
#include "src/baseline/riscv/baseline-compiler-riscv-inl.h"
#elif V8_TARGET_ARCH_RISCV32
#include "src/baseline/riscv/baseline-compiler-riscv-inl.h"
#elif V8_TARGET_ARCH_MIPS64
#include "src/baseline/mips64/baseline-compiler-mips64-inl.h"
#elif V8_TARGET_ARCH_LOONG64
#include "src/baseline/loong64/baseline-compiler-loong64-inl.h"
#else
#error Unsupported target architecture.
#endif

namespace v8 {
namespace internal {
namespace baseline {

#define __ basm_.

#define RCS_BASELINE_SCOPE(rcs)                               \
  RCS_SCOPE(stats_,                                           \
            local_isolate_->is_main_thread()                  \
                ? RuntimeCallCounterId::kCompileBaseline##rcs \
                : RuntimeCallCounterId::kCompileBackgroundBaseline##rcs)

template <typename IsolateT>
Handle<TrustedByteArray> BytecodeOffsetTableBuilder::ToBytecodeOffsetTable(
    IsolateT* isolate) {
  if (bytes_.empty()) return isolate->factory()->empty_trusted_byte_array();
  const uint32_t bytes_size = static_cast<uint32_t>(bytes_.size());
  Handle<TrustedByteArray> table =
      isolate->factory()->NewTrustedByteArray(bytes_size);
  MemCopy(table->begin(), bytes_.data(), bytes_size);
  return table;
}

namespace detail {

#ifdef DEBUG
bool Clobbers(Register target, Register reg) { return target == reg; }
bool Clobbers(Register target, DirectHandle<Object> handle) { return false; }
bool Clobbers(Register target, Tagged<Smi> smi) { return false; }
bool Clobbers(Register target, Tagged<TaggedIndex> index) { return false; }
bool Clobbers(Register target, int32_t imm) { return false; }
bool Clobbers(Register target, RootIndex index) { return false; }
bool Clobbers(Register target, interpreter::Register reg) { return false; }
bool Clobbers(Register target, interpreter::RegisterList list) { return false; }

// We don't know what's inside machine registers or operands, so assume they
// match.
bool MachineTypeMatches(MachineType type, Register reg) { return true; }
bool MachineTypeMatches(MachineType type, MemOperand reg) { return true; }
bool MachineTypeMatches(MachineType type, DirectHandle<HeapObject> handle) {
  return type.IsTagged() && !type.IsTaggedSigned();
}
bool MachineTypeMatches(MachineType type, Tagged<Smi> handle) {
  return type.IsTagged() && !type.IsTaggedPointer();
}
bool MachineTypeMatches(MachineType type, Tagged<TaggedIndex> handle) {
  // Tagged<TaggedIndex> doesn't have a separate type, so check for the same
  // type as for Smis.
  return type.IsTagged() && !type.IsTaggedPointer();
}
bool MachineTypeMatches(MachineType type, int32_t imm) {
  // 32-bit immediates can be used for 64-bit params -- they'll be
  // zero-extended.
  return type.representation() == MachineRepresentation::kWord32 ||
         type.representation() == MachineRepresentation::kWord64;
}
bool MachineTypeMatches(MachineType type, RootIndex index) {
  return type.IsTagged() && !type.IsTaggedSigned();
}
bool MachineTypeMatches(MachineType type, interpreter::Register reg) {
  return type.IsTagged();
}

template <typename Descriptor, typename... Args>
struct CheckArgsHelper;

template <typename Descriptor>
struct CheckArgsHelper<Descriptor> {
  static void Check(BaselineAssembler* masm, int i) {
    if (Descriptor::AllowVarArgs()) {
      CHECK_GE(i, Descriptor::GetParameterCount());
    } else {
      CHECK_EQ(i, Descriptor::GetParameterCount());
    }
  }
};

template <typename Descriptor, typename Arg, typename... Args>
struct CheckArgsHelper<Descriptor, Arg, Args...> {
  static void Check(BaselineAssembler* masm, int i, Arg arg, Args... args) {
    if (i >= Descriptor::GetParameterCount()) {
      CHECK(Descriptor::AllowVarArgs());
      return;
    }
    CHECK(MachineTypeMatches(Descriptor().GetParameterType(i), arg));
    CheckArgsHelper<Descriptor, Args...>::Check(masm, i + 1, args...);
  }
};

template <typename Descriptor, typename... Args>
struct CheckArgsHelper<Descriptor, interpreter::RegisterList, Args...> {
  static void Check(BaselineAssembler* masm, int i,
                    interpreter::RegisterList list, Args... args) {
    for (int reg_index = 0; reg_index < list.register_count();
         ++reg_index, ++i) {
      if (i >= Descriptor::GetParameterCount()) {
        CHECK(Descriptor::AllowVarArgs());
        return;
      }
      CHECK(MachineTypeMatches(Descriptor().GetParameterType(i),
                               list[reg_index]));
    }
    CheckArgsHelper<Descriptor, Args...>::Check(masm, i, args...);
  }
};

template <typename Descriptor, typename... Args>
void CheckArgs(BaselineAssembler* masm, Args... args) {
  CheckArgsHelper<Descriptor, Args...>::Check(masm, 0, args...);
}

void CheckSettingDoesntClobber(Register target) {}
template <typename Arg, typename... Args>
void CheckSettingDoesntClobber(Register target, Arg arg, Args... args) {
  DCHECK(!Clobbers(target, arg));
  CheckSettingDoesntClobber(target, args...);
}

#else  // DEBUG

template <typename Descriptor, typename... Args>
void CheckArgs(Args... args) {}

template <typename... Args>
void CheckSettingDoesntClobber(Register target, Args... args) {}

#endif  // DEBUG

template <typename Descriptor, int ArgIndex, bool kIsRegister, typename... Args>
struct ArgumentSettingHelper;

template <typename Descriptor, int ArgIndex, bool kIsRegister>
struct ArgumentSettingHelper<Descriptor, ArgIndex, kIsRegister> {
  static void Set(BaselineAssembler* masm) {
    // Should only ever be called for the end of register arguments.
    static_assert(ArgIndex == Descriptor::GetRegisterParameterCount());
  }
};

template <typename Descriptor, int ArgIndex, typename Arg, typename... Args>
struct ArgumentSettingHelper<Descriptor, ArgIndex, true, Arg, Args...> {
  static void Set(BaselineAssembler* masm, Arg arg, Args... args) {
    static_assert(ArgIndex < Descriptor::GetRegisterParameterCount());
    Register target = Descriptor::GetRegisterParameter(ArgIndex);
    CheckSettingDoesntClobber(target, args...);
#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
    // A later argument may still read the cache.
    DCHECK(!masm->RegCacheUses(target));
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE
    masm->Move(target, arg);
    ArgumentSettingHelper<Descriptor, ArgIndex + 1,
                          (ArgIndex + 1 <
                           Descriptor::GetRegisterParameterCount()),
                          Args...>::Set(masm, args...);
  }
};

template <typename Descriptor, int ArgIndex>
struct ArgumentSettingHelper<Descriptor, ArgIndex, true,
                             interpreter::RegisterList> {
  static void Set(BaselineAssembler* masm, interpreter::RegisterList list) {
    static_assert(ArgIndex < Descriptor::GetRegisterParameterCount());
    DCHECK_EQ(ArgIndex + list.register_count(),
              Descriptor::GetRegisterParameterCount());
    for (int i = 0; ArgIndex + i < Descriptor::GetRegisterParameterCount();
         ++i) {
      Register target = Descriptor::GetRegisterParameter(ArgIndex + i);
#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
      DCHECK(!masm->RegCacheUses(target));
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE
      // Cache-aware overload.
      masm->Move(target, list[i]);
    }
  }
};

template <typename Descriptor, int ArgIndex, typename Arg, typename... Args>
struct ArgumentSettingHelper<Descriptor, ArgIndex, false, Arg, Args...> {
  static void Set(BaselineAssembler* masm, Arg arg, Args... args) {
    if (Descriptor::kStackArgumentOrder == StackArgumentOrder::kDefault) {
      masm->Push(arg, args...);
    } else {
      masm->PushReverse(arg, args...);
    }
  }
};

template <Builtin kBuiltin, typename... Args>
void MoveArgumentsForBuiltin(BaselineAssembler* masm, Args... args) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  CheckArgs<Descriptor>(masm, args...);
  ArgumentSettingHelper<Descriptor, 0,
                        (0 < Descriptor::GetRegisterParameterCount()),
                        Args...>::Set(masm, args...);
  if (Descriptor::HasContextParameter()) {
    masm->LoadContext(Descriptor::ContextRegister());
  }
}

}  // namespace detail

namespace {

AssemblerOptions BaselineAssemblerOptions(Isolate* isolate) {
  AssemblerOptions options = AssemblerOptions::Default(isolate);
  options.builtin_call_jump_mode =
      isolate->is_short_builtin_calls_enabled()
          ? BuiltinCallJumpMode::kPCRelative
          : kFallbackBuiltinCallJumpModeForBaseline;
  return options;
}

// Rough upper-bound estimate. Copying the data is most likely more expensive
// than pre-allocating a large enough buffer.
#ifdef V8_TARGET_ARCH_IA32
const int kAverageBytecodeToInstructionRatio = 5;
#else
const int kAverageBytecodeToInstructionRatio = 7;
#endif
std::unique_ptr<AssemblerBuffer> AllocateBuffer(
    DirectHandle<BytecodeArray> bytecodes) {
  base::CheckedNumeric<int> estimated_size;
  {
    DisallowHeapAllocation no_gc;
    estimated_size = BaselineCompiler::EstimateInstructionSize(*bytecodes);
  }
  int raw_estimated_size;
  if (!estimated_size.AssignIfValid(&raw_estimated_size) ||
      raw_estimated_size > Assembler::kMaximalBufferSize) {
    V8::FatalProcessOutOfMemory(nullptr, "BaselineCompiler::AllocateBuffer");
  }
  int rounded_size = RoundUp(raw_estimated_size, 4 * KB);
  if (rounded_size > Assembler::kMaximalBufferSize) {
    V8::FatalProcessOutOfMemory(nullptr, "BaselineCompiler::AllocateBuffer");
  }
  return NewAssemblerBuffer(rounded_size);
}
}  // namespace

BaselineCompiler::BaselineCompiler(
    LocalIsolate* local_isolate,
    Handle<SharedFunctionInfo> shared_function_info,
    Handle<BytecodeArray> bytecode)
    : local_isolate_(local_isolate),
      stats_(local_isolate->runtime_call_stats()),
      shared_function_info_(shared_function_info),
      bytecode_(bytecode),
      zone_(local_isolate->allocator(), ZONE_NAME),
      masm_(
          local_isolate->GetMainThreadIsolateUnsafe(), &zone_,
          BaselineAssemblerOptions(local_isolate->GetMainThreadIsolateUnsafe()),
          CodeObjectRequired{false}, AllocateBuffer(bytecode)),
      basm_(&masm_),
      iterator_(bytecode_),
      allow_sparkplug_plus_(v8_flags.sparkplug_plus &&
                            local_isolate->is_short_builtin_calls_enabled()),
      labels_(zone_.AllocateArray<Label>(bytecode_->length())),
      label_tags_(kLabelTagsPerOffset * bytecode_->length(), &zone_) {
  // Empirically determined expected size of the offset table at the 95th %ile,
  // based on the size of the bytecode, to be:
  //
  //   16 + (bytecode size) / 4
  bytecode_offset_table_builder_.Reserve(
      std::bit_ceil<size_t>(16 + bytecode_->Size() / 4));
}

void BaselineCompiler::GenerateCode() {
#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
  if (v8_flags.sparkplug_reg_cache) {
    reg_cache_pool_ = detail::ChooseRegCachePool();
  }
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE
  {
    RCS_BASELINE_SCOPE(PreVisit);
    // Mark exception handlers as valid indirect jump targets. This is required
    // when CFI is enabled, to allow indirect jumps into baseline code.
    HandlerTable table(*bytecode_);
    for (uint32_t i = 0; i < table.NumberOfRangeEntries(); ++i) {
      MarkIndirectJumpTarget(table.GetRangeHandler(i));
    }
    for (; !iterator_.done(); iterator_.Advance()) {
      PreVisitSingleBytecode();
    }
    iterator_.Reset();
  }
  SelectRegCacheSlots();

  // No code generated yet.
  DCHECK_EQ(__ pc_offset(), 0);
  __ CodeEntry();

#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  __ AssertInSandboxedExecutionMode();
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT

  {
    RCS_BASELINE_SCOPE(Visit);
    Prologue();
    AddPosition();
    for (; !iterator_.done(); iterator_.Advance()) {
      VisitSingleBytecode();
      AddPosition();
    }
  }
}

MaybeHandle<Code> BaselineCompiler::Build() {
  RCS_BASELINE_SCOPE(Build);
  CodeDesc desc;
  __ GetCode(local_isolate_, &desc);

  // Allocate the bytecode offset table.
  Handle<TrustedByteArray> bytecode_offset_table =
      bytecode_offset_table_builder_.ToBytecodeOffsetTable(local_isolate_);

  Factory::CodeBuilder code_builder(local_isolate_, desc, CodeKind::BASELINE);
  code_builder.set_bytecode_offset_table(bytecode_offset_table);
  if (shared_function_info_->HasInterpreterData(local_isolate_)) {
    // The SFI lives inside the sandbox and may have been mutated between the
    // main-thread snapshot of |bytecode_| and this background-thread re-read.
    // Refuse to bake a foreign InterpreterData (whose bytecode_array() does
    // not match the snapshot) into the trusted Code object.
    Handle<InterpreterData> interpreter_data(
        shared_function_info_->interpreter_data(local_isolate_),
        local_isolate_);
    SBXCHECK_EQ(interpreter_data->bytecode_array(), *bytecode_);
    code_builder.set_interpreter_data(interpreter_data);
  } else {
    code_builder.set_interpreter_data(bytecode_);
  }
  code_builder.set_parameter_count(bytecode_->parameter_count());
  return code_builder.TryBuild();
}

base::CheckedNumeric<int> BaselineCompiler::EstimateInstructionSize(
    Tagged<BytecodeArray> bytecode) {
  return base::CheckedNumeric<int>(bytecode->length()) *
         kAverageBytecodeToInstructionRatio;
}

interpreter::Register BaselineCompiler::RegisterOperand(int operand_index) {
  return iterator().GetRegisterOperand(operand_index);
}

void BaselineCompiler::LoadRegister(Register output, int operand_index) {
  __ LoadRegister(output, RegisterOperand(operand_index));
}

void BaselineCompiler::StoreRegister(int operand_index, Register value) {
#ifdef DEBUG
  effect_state_.CheckEffect();
#endif
  __ Move(RegisterOperand(operand_index), value);
}

void BaselineCompiler::StoreRegisterPair(int operand_index, Register val0,
                                         Register val1) {
#ifdef DEBUG
  effect_state_.CheckEffect();
#endif
  interpreter::Register reg0, reg1;
  std::tie(reg0, reg1) = iterator().GetRegisterPairOperand(operand_index);
  __ StoreRegister(reg0, val0);
  __ StoreRegister(reg1, val1);
}
template <typename Type>
Handle<Type> BaselineCompiler::Constant(int operand_index) {
  return Cast<Type>(
      iterator().GetConstantForOperand(operand_index, local_isolate_));
}
Tagged<Smi> BaselineCompiler::ConstantSmi(int operand_index) {
  return iterator().GetConstantAtIndexAsSmi(operand_index);
}
template <typename Type>
void BaselineCompiler::LoadConstant(Register output, int operand_index) {
  __ Move(output, Constant<Type>(operand_index));
}
uint32_t BaselineCompiler::Uint(int operand_index) {
  return iterator().GetUnsignedImmediateOperand(operand_index);
}
int32_t BaselineCompiler::Int(int operand_index) {
  return iterator().GetImmediateOperand(operand_index);
}
uint32_t BaselineCompiler::ConstantPoolIndex(int operand_index) {
  return iterator().GetConstantPoolIndexOperand(operand_index);
}
uint32_t BaselineCompiler::FeedbackSlot(int operand_index) {
  return iterator().GetFeedbackSlotOperand(operand_index);
}
uint32_t BaselineCompiler::ContextSlot(int operand_index) {
  return iterator().GetContextSlotOperand(operand_index);
}
uint32_t BaselineCompiler::CoverageSlot(int operand_index) {
  return iterator().GetCoverageSlotOperand(operand_index);
}
uint32_t BaselineCompiler::Flag8(int operand_index) {
  return iterator().GetFlag8Operand(operand_index);
}
uint32_t BaselineCompiler::Flag16(int operand_index) {
  return iterator().GetFlag16Operand(operand_index);
}
uint8_t BaselineCompiler::EmbeddedFeedback(int operand_index) {
  return iterator().GetEmbeddedFeedback(operand_index);
}
uint32_t BaselineCompiler::RegisterCount(int operand_index) {
  return iterator().GetRegisterCountOperand(operand_index);
}
Tagged<TaggedIndex> BaselineCompiler::ConstantPoolIndexAsTagged(
    int operand_index) {
  return TaggedIndex::FromIntptr(ConstantPoolIndex(operand_index));
}
Tagged<TaggedIndex> BaselineCompiler::FeedbackSlotAsTagged(int operand_index) {
  return TaggedIndex::FromIntptr(FeedbackSlot(operand_index));
}
Tagged<TaggedIndex> BaselineCompiler::ContextSlotAsTagged(int operand_index) {
  return TaggedIndex::FromIntptr(ContextSlot(operand_index));
}
Tagged<TaggedIndex> BaselineCompiler::CoverageSlotAsTagged(int operand_index) {
  return TaggedIndex::FromIntptr(CoverageSlot(operand_index));
}
Tagged<TaggedIndex> BaselineCompiler::UintAsTagged(int operand_index) {
  return TaggedIndex::FromIntptr(Uint(operand_index));
}
Tagged<Smi> BaselineCompiler::ConstantPoolIndexAsSmi(int operand_index) {
  return Smi::FromInt(ConstantPoolIndex(operand_index));
}
Tagged<Smi> BaselineCompiler::FeedbackSlotAsSmi(int operand_index) {
  return Smi::FromInt(FeedbackSlot(operand_index));
}
Tagged<Smi> BaselineCompiler::ContextSlotAsSmi(int operand_index) {
  return Smi::FromInt(ContextSlot(operand_index));
}
Tagged<Smi> BaselineCompiler::CoverageSlotAsSmi(int operand_index) {
  return Smi::FromInt(CoverageSlot(operand_index));
}
Tagged<Smi> BaselineCompiler::AbortReasonAsSmi(int operand_index) {
  return Smi::FromEnum(iterator().GetAbortReasonOperand(operand_index));
}
Tagged<Smi> BaselineCompiler::IntAsSmi(int operand_index) {
  return Smi::FromInt(Int(operand_index));
}
Tagged<Smi> BaselineCompiler::UintAsSmi(int operand_index) {
  return Smi::FromInt(Uint(operand_index));
}
Tagged<Smi> BaselineCompiler::Flag8AsSmi(int operand_index) {
  return Smi::FromInt(Flag8(operand_index));
}
Tagged<Smi> BaselineCompiler::Flag16AsSmi(int operand_index) {
  return Smi::FromInt(Flag16(operand_index));
}

MemOperand BaselineCompiler::FeedbackVector() {
  return __ FeedbackVectorOperand();
}

void BaselineCompiler::LoadFeedbackVector(Register output) {
  ASM_CODE_COMMENT(&masm_);
  __ Move(output, __ FeedbackVectorOperand());
}

void BaselineCompiler::LoadClosureFeedbackArray(Register output) {
  LoadFeedbackVector(output);
  __ LoadTaggedField(
      output, output,
      offsetof(::v8::internal::FeedbackVector, closure_feedback_cell_array_));
}

void BaselineCompiler::SelectBooleanConstant(
    Register output, std::function<void(Label*, Label::Distance)> jump_func) {
  Label done, set_true;
  jump_func(&set_true, Label::kNear);
  __ LoadRoot(output, RootIndex::kFalseValue);
  __ Jump(&done, Label::kNear);
  __ Bind(&set_true);
  __ LoadRoot(output, RootIndex::kTrueValue);
  __ Bind(&done);
}

void BaselineCompiler::AddPosition() {
  bytecode_offset_table_builder_.AddPosition(__ pc_offset());
}

#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
namespace {
// True if the Sparkplug visitor for `bc` neither calls nor Binds, so copies
// survive it. VisitSingleBytecode DCHECKs this; keep the list explicit rather
// than derived from Ignition's side-effect ranges.
bool IsRegCacheTransparent(interpreter::Bytecode bc) {
  switch (bc) {
#define SHORT_STAR_CASE(Name, ...) case interpreter::Bytecode::k##Name:
    SHORT_STAR_BYTECODE_LIST(SHORT_STAR_CASE)
#undef SHORT_STAR_CASE
    case interpreter::Bytecode::kLdar:
    case interpreter::Bytecode::kStar:
    case interpreter::Bytecode::kMov:
    case interpreter::Bytecode::kLdaZero:
    case interpreter::Bytecode::kLdaSmi:
    case interpreter::Bytecode::kLdaUndefined:
    case interpreter::Bytecode::kLdaNull:
    case interpreter::Bytecode::kLdaTheHole:
    case interpreter::Bytecode::kLdaTdzHole:
    case interpreter::Bytecode::kLdaTrue:
    case interpreter::Bytecode::kLdaFalse:
    case interpreter::Bytecode::kLdaConstant:
    case interpreter::Bytecode::kLdaContextSlotNoCell:
    case interpreter::Bytecode::kLdaImmutableContextSlot:
    case interpreter::Bytecode::kLdaCurrentContextSlotNoCell:
    case interpreter::Bytecode::kLdaImmutableCurrentContextSlot:
    case interpreter::Bytecode::kPushContext:
    case interpreter::Bytecode::kPopContext:
      return true;
    default:
      return false;
  }
}

// Which operands of a bytecode are register inputs / outputs, one bit per
// operand index. Built at compile time from BYTECODE_LIST so the scan can skip
// the (mostly non-register) operands without decoding their types.
struct RegisterOperandMask {
  uint8_t inputs = 0;
  uint8_t outputs = 0;
};

constexpr bool IsRegisterInput(interpreter::OperandType type) {
  switch (type) {
#define CASE(Name, _) case interpreter::OperandType::k##Name:
    REGISTER_INPUT_OPERAND_TYPE_LIST(CASE)
    CASE(RegInOut, _)
#undef CASE
    return true;
    default:
      return false;
  }
}

constexpr bool IsRegisterOutput(interpreter::OperandType type) {
  switch (type) {
#define CASE(Name, _) case interpreter::OperandType::k##Name:
    REGISTER_OUTPUT_OPERAND_TYPE_LIST(CASE)
    CASE(RegInOut, _)
#undef CASE
    return true;
    default:
      return false;
  }
}

template <interpreter::OperandType... kTypes>
constexpr RegisterOperandMask RegisterOperandMaskOf() {
  constexpr int kCount = sizeof...(kTypes);
  static_assert(kCount <= interpreter::Bytecodes::kMaxOperands);
  // kNone keeps the array non-empty for operand-less bytecodes.
  constexpr interpreter::OperandType kList[] = {
      kTypes..., interpreter::OperandType::kNone};
  RegisterOperandMask mask;
  for (int i = 0; i < kCount; ++i) {
    if (IsRegisterInput(kList[i])) mask.inputs |= 1 << i;
    if (IsRegisterOutput(kList[i])) mask.outputs |= 1 << i;
  }
  return mask;
}

// BYTECODE_LIST spells operand types unqualified.
using interpreter::OperandType;

constexpr RegisterOperandMask kRegisterOperandMasks[] = {
#define MASK(Name, ImplicitUse, ...) RegisterOperandMaskOf<__VA_ARGS__>(),
    BYTECODE_LIST(MASK, MASK)
#undef MASK
};
static_assert(std::size(kRegisterOperandMasks) ==
              interpreter::Bytecodes::kBytecodeCount);

// True if operand `operand_index` of `bc` is read from its stack slot directly.
bool OperandBypassesRegCacheReadPath(interpreter::Bytecode bc,
                                     int operand_index) {
  switch (bc) {
    case interpreter::Bytecode::kTestReferenceEqual:
      return operand_index == 0;
    case interpreter::Bytecode::kJumpIfForInDone:
    case interpreter::Bytecode::kJumpIfForInDoneConstant:
      return operand_index == 2;
    case interpreter::Bytecode::kForInStep:
      return operand_index == 0;
    case interpreter::Bytecode::kSuspendGenerator:
      return operand_index == 1;
    default:
      return false;
  }
}

}  // namespace

namespace reg_cache {

RegisterIndexSpace::RegisterIndexSpace(Handle<BytecodeArray> bytecode)
    : lo_(std::min({interpreter::Register::FromParameterIndex(
                        std::max(0, bytecode->parameter_count() - 1))
                        .index(),
                    interpreter::Register::function_closure().index(),
                    interpreter::Register::current_context().index(),
                    interpreter::Register::bytecode_array().index(),
                    interpreter::Register::bytecode_offset().index(),
                    interpreter::Register::feedback_vector().index(),
                    interpreter::Register::argument_count().index()})),
      hi_(bytecode->register_count()) {}

WindowAllocator::WindowAllocator(const RegisterIndexSpace& space, int pool_size,
                                 RegCacheSlotRemaps* remaps, Zone* zone)
    : space_(space),
      pool_size_(pool_size),
      remaps_(remaps),
      open_(space.size(), OpenEvent{-1, 0, 0, -1, -1}, zone),
      open_regs_(zone),
      live_ranges_(zone) {}

void WindowAllocator::Open(int reg_index, int offset, int bc_index) {
  const int dense = space_.Dense(reg_index);
  DCHECK_LT(open_[dense].hits, 0);
  open_[dense] =
      OpenEvent{0, offset, bc_index, -1, static_cast<int>(open_regs_.size())};
  open_regs_.push_back(dense);
}

void WindowAllocator::Hit(int reg_index, int bc_index) {
  const int dense = space_.Dense(reg_index);
  if (open_[dense].hits < 0) return;
  OpenEvent& ev = open_[dense];
  ev.last_hit_bc_index = bc_index;
  ev.hits++;
}

void WindowAllocator::Settle(int reg_index) {
  const int dense = space_.Dense(reg_index);
  if (open_[dense].hits < 0) return;
  RecordLiveRange(open_[dense], reg_index);
  open_[dense].hits = -1;
  // Swap-remove in O(1).
  const int pos = open_[dense].open_regs_pos;
  DCHECK_EQ(open_regs_[pos], dense);
  const int last = open_regs_.back();
  open_regs_[pos] = last;
  open_[last].open_regs_pos = pos;
  open_regs_.pop_back();
}

void WindowAllocator::FlushWindow() {
  if (!open_regs_.empty()) {
    // Order is irrelevant: Allocate() sorts by (open_bc, reg_index).
    for (int dense : open_regs_)
      RecordLiveRange(open_[dense], space_.Sparse(dense));
    for (int dense : open_regs_) open_[dense].hits = -1;
    open_regs_.clear();
  }
  Allocate();
  live_ranges_.clear();
}

void WindowAllocator::RecordLiveRange(const OpenEvent& ev, int reg_index) {
  if (ev.hits < 1) return;
  live_ranges_.push_back(LiveRange{ev.open_bc_index, ev.last_hit_bc_index,
                                   static_cast<uint32_t>(ev.open_offset),
                                   reg_index});
}

// Greedy interval scheduling. A slot frees strictly after its occupant's last
// read; a register keeps the slot it already owns.
void WindowAllocator::Allocate() {
  if (live_ranges_.empty()) return;
  if (live_ranges_.size() > 1) {
    std::sort(live_ranges_.begin(), live_ranges_.end(),
              [](const LiveRange& a, const LiveRange& b) {
                return a.open_bc != b.open_bc ? a.open_bc < b.open_bc
                                              : a.reg_index < b.reg_index;
              });
  }
  int slot_free_at[BaselineAssembler::kMaxRegCacheRegs];
  interpreter::Register slot_reg[BaselineAssembler::kMaxRegCacheRegs];
  for (int p = 0; p < pool_size_; ++p) {
    slot_free_at[p] = std::numeric_limits<int>::min();
    slot_reg[p] = interpreter::Register::invalid_value();
  }
  for (const LiveRange& range : live_ranges_) {
    const interpreter::Register reg(range.reg_index);
    int chosen = -1;
    for (int p = 0; p < pool_size_; ++p) {
      if (slot_reg[p] == reg) {
        // Equal when one bytecode reads, then rewrites, the register.
        DCHECK_LE(slot_free_at[p], range.open_bc);
        chosen = p;
        break;
      }
    }
    if (chosen < 0) {
      for (int p = 0; p < pool_size_; ++p) {
        if (slot_free_at[p] < range.open_bc) {
          chosen = p;
          break;
        }
      }
    }
    if (chosen < 0) continue;  // Pool exhausted.
    slot_free_at[chosen] = range.last_hit_bc;
    slot_reg[chosen] = reg;
    remaps_->push_back(RegCacheSlotRemap{range.open_offset,
                                         static_cast<uint8_t>(chosen), reg});
  }
}

void ScanRegCacheWindows(Handle<BytecodeArray> bytecode,
                         interpreter::BytecodeArrayIterator& it, int pool_size,
                         const BitVector& label_tags,
                         RegCacheSlotRemaps* remaps, Zone* zone) {
  DCHECK_GE(pool_size, 1);
  DCHECK_LE(pool_size, BaselineAssembler::kMaxRegCacheRegs);
  const RegisterIndexSpace space(bytecode);

  WindowAllocator allocator(space, pool_size, remaps, zone);

  int bc_index = 0;

  for (; !it.done(); it.Advance()) {
    int offset = it.current_offset();
    if (IsAnyJumpTarget(label_tags, offset)) allocator.EndWindow();

    interpreter::Bytecode bc = it.current_bytecode();
    // A boundary bytecode still belongs to its window.
    const bool boundary = !IsRegCacheTransparent(bc);

    // Visit only the register operands.
    const RegisterOperandMask mask =
        kRegisterOperandMasks[static_cast<size_t>(bc)];
#ifdef DEBUG
    for (int i = 0; i < interpreter::Bytecodes::NumberOfOperands(bc); ++i) {
      interpreter::OperandType t =
          interpreter::Bytecodes::GetOperandType(bc, i);
      DCHECK_EQ(((mask.inputs >> i) & 1) != 0,
                interpreter::Bytecodes::IsRegisterInputOperandType(t));
      DCHECK_EQ(((mask.outputs >> i) & 1) != 0,
                interpreter::Bytecodes::IsRegisterOutputOperandType(t));
    }
#endif
    for (unsigned todo = mask.inputs | mask.outputs; todo != 0;
         todo &= todo - 1) {
      const int i = base::bits::CountTrailingZeros(todo);
      const bool is_input = (mask.inputs >> i) & 1;
      const bool is_output = (mask.outputs >> i) & 1;
      // Move() and Push() both read through the cache.
      const bool reads_via_cache = !OperandBypassesRegCacheReadPath(bc, i);

      interpreter::Register first = it.GetRegisterOperand(i);
      // Covers lists, pairs and triples.
      const uint32_t range = it.GetRegisterOperandRange(i);
      for (uint32_t r = 0; r < range; ++r) {
        interpreter::Register reg(first.index() + static_cast<int>(r));
        if (reg.is_current_context() || reg.is_function_closure()) continue;

        // Copies open on stores only.
        if (is_input && reads_via_cache && allocator.IsOpen(reg.index())) {
          allocator.Hit(reg.index(), bc_index);
        }
        if (is_output) {
          allocator.Settle(reg.index());
          if (!boundary) allocator.Open(reg.index(), offset, bc_index);
        }
      }
    }
    // Short Star has no register operand.
    if (interpreter::Bytecodes::IsShortStar(bc)) {
      interpreter::Register reg = interpreter::Register::FromShortStar(bc);
      allocator.Settle(reg.index());
      if (!boundary) allocator.Open(reg.index(), offset, bc_index);
    }
    if (boundary) allocator.EndWindow();
    ++bc_index;
  }
  allocator.EndWindow();
}
}  // namespace reg_cache
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE

void BaselineCompiler::SelectRegCacheSlots() {
#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
  const BaselineAssembler::RegCachePoolChoice& pool = reg_cache_pool_;
  if (pool.size <= 0) return;
  RCS_BASELINE_SCOPE(SelectRegCache);

  reg_cache::ScanRegCacheWindows(bytecode_, iterator_, pool.size, label_tags_,
                                 &reg_cache_remaps_, &zone_);
  iterator_.Reset();
  if (reg_cache_remaps_.empty()) return;
  reg_cache_remap_cursor_ = 0;
  basm_.ConfigureRegCachePool(pool);
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE
}

void BaselineCompiler::PreVisitSingleBytecode() {
  interpreter::Bytecode bytecode = iterator().current_bytecode();
  switch (bytecode) {
    case interpreter::Bytecode::kJumpLoop:
      EnsureLabel(iterator().GetJumpTargetOffset(),
                  MarkAsIndirectJumpTarget{true});
      break;
    default:
      break;
  }
#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
  // SelectRegCacheSlots needs all jump targets before Visit labels them.
  if (reg_cache_pool_.size > 0) {
    if (interpreter::Bytecodes::IsSwitch(bytecode)) {
      for (interpreter::JumpTableTargetOffset target :
           iterator().GetJumpTableTargetOffsets()) {
        EnsureLabel(target.target_offset);
      }
    } else if (interpreter::Bytecodes::IsForwardJump(bytecode)) {
      EnsureLabel(iterator().GetJumpTargetOffset());
    }
  }
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE
}

void BaselineCompiler::VisitSingleBytecode() {
#ifdef DEBUG
  effect_state_.clear();
#endif
  int offset = iterator().current_offset();
  if (IsJumpTarget(offset)) __ Bind(&labels_[offset]);
  // This is required when CFI is enabled.
  if (IsIndirectJumpTarget(offset)) {
    __ JumpTarget();
  }
#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
  // Indirect targets are merges without a Bind.
  if (IsIndirectJumpTarget(offset)) {
    __ InvalidateRegCache();
  }

  // Jump targets were invalidated above (Bind) and the previous
  // non-transparent bytecode invalidated at its end.
  if (!reg_cache_remaps_.empty()) {
    // Apply this offset's remaps; only those entries may mirror stores.
    BaselineAssembler::RegCacheMask reuse_mask = 0;
    while (reg_cache_remap_cursor_ < reg_cache_remaps_.size() &&
           reg_cache_remaps_[reg_cache_remap_cursor_].offset <=
               static_cast<uint32_t>(offset)) {
      const RegCacheSlotRemap& remap =
          reg_cache_remaps_[reg_cache_remap_cursor_++];
      DCHECK_EQ(remap.offset, static_cast<uint32_t>(offset));
      __ RemapRegCacheSlot(remap.pool_index, remap.reg);
      reuse_mask |= 1u << remap.pool_index;
    }
    __ set_reg_cache_reuse_mask(reuse_mask);
  }
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE

  ASM_CODE_COMMENT_STRING(&masm_, [&]() {
    std::ostringstream str;
    iterator().PrintCurrentBytecodeTo(str);
    return str.str();
  });

  VerifyFrame();

#ifdef V8_DUMPLING
  if (v8_flags.sparkplug_dumping) {
    EmitTraceBytecodeRuntimeCall(Runtime::kDumpExecutionFrame);
  }
#endif

#ifdef V8_TRACE_UNOPTIMIZED
  TraceBytecode(Runtime::kTraceUnoptimizedBytecodeEntry);
#endif

  {
    interpreter::Bytecode bytecode = iterator().current_bytecode();

#ifdef DEBUG
    std::optional<EnsureAccumulatorPreservedScope> accumulator_preserved_scope;
    // We should make sure to preserve the accumulator whenever the bytecode
    // isn't registered as writing to it. We can't do this for jumps, switches,
    // returns, unconditional throws, or aborts though, since control flow does
    // not fall through to the end of this scope.
    if (v8_flags.slow_debug_code &&
        !interpreter::Bytecodes::WritesOrClobbersAccumulator(bytecode) &&
        !interpreter::Bytecodes::IsJump(bytecode) &&
        !interpreter::Bytecodes::IsSwitch(bytecode) &&
        !interpreter::Bytecodes::Returns(bytecode) &&
        !interpreter::Bytecodes::UnconditionallyThrows(bytecode) &&
        bytecode != interpreter::Bytecode::kAbort) {
      accumulator_preserved_scope.emplace(&basm_);
    }
#endif  // DEBUG

#if defined(V8_ENABLE_SPARKPLUG_REG_CACHE) && defined(DEBUG)
    const uint32_t reg_cache_invalidations = __ reg_cache_invalidations();
#endif

    switch (bytecode) {
#define BYTECODE_CASE(name, ...)       \
  case interpreter::Bytecode::k##name: \
    Visit##name();                     \
    break;
      BYTECODE_LIST(BYTECODE_CASE, BYTECODE_CASE)
#undef BYTECODE_CASE
    }

#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
    // The scan keeps copies alive across transparent bytecodes only.
    DCHECK_IMPLIES(IsRegCacheTransparent(bytecode),
                   __ reg_cache_invalidations() == reg_cache_invalidations);
    // Not every window boundary Binds or calls (e.g. a conditional jump).
    if (!IsRegCacheTransparent(bytecode)) __ InvalidateRegCache();
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE
  }

#ifdef DEBUG
  // We've now executed the bytecode, so any remaining effects (e.g. tracing)
  // are skippable.
  effect_state_.safe_to_skip = true;
#endif

#ifdef V8_TRACE_UNOPTIMIZED
  TraceBytecode(Runtime::kTraceUnoptimizedBytecodeExit);
#endif
}

void BaselineCompiler::VerifyFrame() {
  if (v8_flags.slow_debug_code) {
    ASM_CODE_COMMENT(&masm_);
    __ RecordComment(" -- Verify frame size");
    VerifyFrameSize();

    __ RecordComment(" -- Verify feedback vector");
    {
      BaselineAssembler::ScratchRegisterScope temps(&basm_);
      Register scratch = temps.AcquireScratch();
      __ Move(scratch, __ FeedbackVectorOperand());
      Label is_smi, is_ok;
      __ JumpIfSmi(scratch, &is_smi);
      __ JumpIfObjectTypeFast(kEqual, scratch, FEEDBACK_VECTOR_TYPE, &is_ok);
      // Not merges: binding through basm_ would drop the cache and hide
      // stale-cache bugs under --slow-debug-code.
      masm_.bind(&is_smi);
      __ masm()->Abort(AbortReason::kExpectedFeedbackVector);
      masm_.bind(&is_ok);
    }

    // TODO(leszeks): More verification.
  }
}

#ifdef V8_TRACE_UNOPTIMIZED
void BaselineCompiler::TraceBytecode(Runtime::FunctionId function_id) {
  if (!v8_flags.trace_baseline_exec) return;
  ASM_CODE_COMMENT_STRING(&masm_,
                          function_id == Runtime::kTraceUnoptimizedBytecodeEntry
                              ? "Trace bytecode entry"
                              : "Trace bytecode exit");
  EmitTraceBytecodeRuntimeCall(function_id);
}
#endif  // V8_TRACE_UNOPTIMIZED

#if defined(V8_TRACE_UNOPTIMIZED) || defined(V8_DUMPLING)
void BaselineCompiler::EmitTraceBytecodeRuntimeCall(
    Runtime::FunctionId function_id) {
#ifdef V8_TRACE_UNOPTIMIZED
  if (!v8_flags.trace_baseline_exec) return;
#endif  // V8_TRACE_UNOPTIMIZED
#ifdef V8_DUMPLING
  if (!v8_flags.sparkplug_dumping) return;
#endif  // V8_DUMPLING
  SaveAccumulatorScope accumulator_scope(this, &basm_);
  CallRuntime(function_id, bytecode_,
              Smi::FromInt(BytecodeArray::kHeaderSize - kHeapObjectTag +
                           iterator().current_offset()),
              kInterpreterAccumulatorRegister);
}
#endif  // V8_TRACE_UNOPTIMIZED || V8_DUMPLING

#define DECLARE_VISITOR(name, ...) void Visit##name();
BYTECODE_LIST(DECLARE_VISITOR, DECLARE_VISITOR)
#undef DECLARE_VISITOR

#define DECLARE_VISITOR(name, ...) \
  void VisitIntrinsic##name(interpreter::RegisterList args);
INTRINSICS_LIST(DECLARE_VISITOR)
#undef DECLARE_VISITOR

void BaselineCompiler::UpdateInterruptBudgetAndJumpToLabel(
    int weight, Label* label, Label* skip_interrupt_label,
    StackCheckBehavior stack_check_behavior) {
  if (weight != 0) {
    ASM_CODE_COMMENT(&masm_);
    __ AddToInterruptBudgetAndJumpIfNotExceeded(weight, skip_interrupt_label);

    DCHECK_LT(weight, 0);
    CallRuntime(stack_check_behavior == kEnableStackCheck
                    ? Runtime::kBytecodeBudgetInterruptWithStackCheck_Sparkplug
                    : Runtime::kBytecodeBudgetInterrupt_Sparkplug,
                __ FunctionOperand());
  }
  if (label) __ Jump(label);
}

void BaselineCompiler::JumpIfRoot(RootIndex root) {
  __ JumpIfRoot(kInterpreterAccumulatorRegister, root, BuildForwardJumpLabel());
}

void BaselineCompiler::JumpIfNotRoot(RootIndex root) {
  __ JumpIfNotRoot(kInterpreterAccumulatorRegister, root,
                   BuildForwardJumpLabel());
}

Label* BaselineCompiler::BuildForwardJumpLabel() {
  int target_offset = iterator().GetJumpTargetOffset();
  return EnsureLabel(target_offset);
}

#if defined(DEBUG) || defined(V8_ENABLE_CET_SHADOW_STACK)
// Allowlist to mark builtin calls during which it is impossible that the
// sparkplug frame would have to be deoptimized. Either because they don't
// execute any user code, or because they would anyway replace the current
// frame, e.g., due to OSR.
constexpr static bool BuiltinMayDeopt(Builtin id) {
  switch (id) {
    case Builtin::kSuspendGeneratorBaseline:
    case Builtin::kBaselineOutOfLinePrologue:
    case Builtin::kIncBlockCounter:
    case Builtin::kToObject:
    case Builtin::kStoreContextElementBaseline:
    case Builtin::kStoreCurrentContextElementBaseline:
    // This one explicitly skips the construct if the debugger is enabled.
    case Builtin::kFindNonDefaultConstructorOrConstruct:
      return false;
    default:
      return true;
  }
}
constexpr static bool RuntimeFunctionMayDeopt(Runtime::FunctionId function) {
  switch (function) {
#ifdef V8_TRACE_UNOPTIMIZED
    case Runtime::kTraceUnoptimizedBytecodeEntry:
    case Runtime::kTraceUnoptimizedBytecodeExit:
      return false;
#endif
#ifdef V8_DUMPLING
    case Runtime::kDumpExecutionFrame:
      return false;
#endif
    default:
      return true;
  }
}

#endif  // DEBUG || V8_ENABLE_CET_SHADOW_STACK

template <Builtin kBuiltin, typename... Args>
void BaselineCompiler::CallBuiltin(Args... args) {
#ifdef DEBUG
  effect_state_.CheckEffect();
  if (BuiltinMayDeopt(kBuiltin)) {
    effect_state_.MayDeopt();
  }
#endif
  ASM_CODE_COMMENT(&masm_);
  detail::MoveArgumentsForBuiltin<kBuiltin>(&basm_, args...);
  __ CallBuiltin(kBuiltin);
#ifdef V8_ENABLE_CET_SHADOW_STACK
  if (BuiltinMayDeopt(kBuiltin)) {
    __ MaybeEmitPlaceHolderForDeopt();
  }
#endif  // V8_ENABLE_CET_SHADOW_STACK
}

template <Builtin kBuiltin, typename... Args>
void BaselineCompiler::TailCallBuiltin(Args... args) {
#ifdef DEBUG
  effect_state_.CheckEffect();
#endif
  detail::MoveArgumentsForBuiltin<kBuiltin>(&basm_, args...);
  __ TailCallBuiltin(kBuiltin);
}

template <typename... Args>
void BaselineCompiler::CallRuntime(Runtime::FunctionId function, Args... args) {
#ifdef DEBUG
  effect_state_.CheckEffect();
  if (RuntimeFunctionMayDeopt(function)) {
    effect_state_.MayDeopt();
  }
#endif
  __ LoadContext(kContextRegister);
  int nargs = __ Push(args...);
  __ CallRuntime(function, nargs);
#ifdef V8_ENABLE_CET_SHADOW_STACK
  if (RuntimeFunctionMayDeopt(function)) {
    __ MaybeEmitPlaceHolderForDeopt();
  }
#endif  // V8_ENABLE_CET_SHADOW_STACK
}

// Returns into kInterpreterAccumulatorRegister
void BaselineCompiler::JumpIfToBoolean(bool do_jump_if_true, Label* label,
                                       Label::Distance distance) {
#ifdef V8_STATIC_ROOTS
  Label no_jump;
  if (do_jump_if_true) {
    __ JumpIfStaticRootToBoolean(kInterpreterAccumulatorRegister, label,
                                 distance, &no_jump, Label::kNear);
  } else {
    __ JumpIfStaticRootToBoolean(kInterpreterAccumulatorRegister, &no_jump,
                                 Label::kNear, label, distance);
  }
#endif
  CallBuiltin<Builtin::kToBooleanForBaselineJump>(
      kInterpreterAccumulatorRegister);
  // ToBooleanForBaselineJump returns the ToBoolean value into return reg 1, and
  // the original value into kInterpreterAccumulatorRegister, so we don't have
  // to worry about it getting clobbered.
  static_assert(kReturnRegister0 == kInterpreterAccumulatorRegister);
  __ JumpIfSmi(do_jump_if_true ? kNotEqual : kEqual, kReturnRegister1,
               Smi::FromInt(0), label, distance);

#ifdef V8_STATIC_ROOTS
  __ Bind(&no_jump);
#endif
}

void BaselineCompiler::VisitLdaZero() {
  __ Move(kInterpreterAccumulatorRegister, Smi::FromInt(0));
}

void BaselineCompiler::VisitLdaSmi() {
  Tagged<Smi> constant = Smi::FromInt(iterator().GetImmediateOperand(0));
  __ Move(kInterpreterAccumulatorRegister, constant);
}

void BaselineCompiler::VisitLdaUndefined() {
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);
}

void BaselineCompiler::VisitLdaNull() {
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kNullValue);
}

void BaselineCompiler::VisitLdaTheHole() {
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTheHoleValue);
}

void BaselineCompiler::VisitLdaTdzHole() {
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTdzHoleValue);
}

void BaselineCompiler::VisitLdaTrue() {
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
}

void BaselineCompiler::VisitLdaFalse() {
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
}

void BaselineCompiler::VisitLdaConstant() {
  LoadConstant<HeapObject>(kInterpreterAccumulatorRegister, 0);
}

void BaselineCompiler::VisitLdaGlobal() {
  CallBuiltin<Builtin::kLoadGlobalICBaseline>(Constant<Name>(0),         // name
                                              FeedbackSlotAsTagged(1));  // slot
}

void BaselineCompiler::VisitLdaGlobalInsideTypeof() {
  CallBuiltin<Builtin::kLoadGlobalICInsideTypeofBaseline>(
      Constant<Name>(0),         // name
      FeedbackSlotAsTagged(1));  // slot
}

void BaselineCompiler::VisitStaGlobal() {
  CallBuiltin<Builtin::kStoreGlobalICBaseline>(
      Constant<Name>(0),                // name
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(1));         // slot
}

void BaselineCompiler::VisitPushContext() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  __ LoadContext(context);
  __ StoreContext(kInterpreterAccumulatorRegister);
  StoreRegister(0, context);
}

void BaselineCompiler::VisitPopContext() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  LoadRegister(context, 0);
  __ StoreContext(context);
}

void BaselineCompiler::VisitLdaContextSlotNoCell() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  LoadRegister(context, 0);
  uint32_t index = ContextSlot(1);
  uint32_t depth = Uint(2);
  __ LdaContextSlotNoCell(context, index, depth);
}

void BaselineCompiler::VisitLdaContextSlot() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  Label done;
  LoadRegister(context, 0);
  uint32_t index = ContextSlot(1);
  uint32_t depth = Uint(2);
  __ LdaContextSlotNoCell(
      context, index, depth,
      BaselineAssembler::CompressionMode::kForceDecompression);
  __ JumpIfSmi(kInterpreterAccumulatorRegister, &done);
  __ JumpIfObjectTypeFast(kNotEqual, kInterpreterAccumulatorRegister,
                          CONTEXT_CELL_TYPE, &done, Label::kNear);
  // TODO(victorgomes): inline trivial constant value read from context cell.
  CallBuiltin<Builtin::kLoadFromContextCell>(
      kInterpreterAccumulatorRegister,  // heap number
      context,                          // context
      Smi::FromInt(index));             // slot
  __ Bind(&done);
}

void BaselineCompiler::VisitLdaImmutableContextSlot() {
  VisitLdaContextSlotNoCell();
}

void BaselineCompiler::VisitLdaCurrentContextSlotNoCell() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  __ LoadContext(context);
  __ LoadTaggedField(kInterpreterAccumulatorRegister, context,
                     Context::OffsetOfElementAt(ContextSlot(0)));
}

void BaselineCompiler::VisitLdaCurrentContextSlot() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  Label done;
  uint32_t index = ContextSlot(0);
  __ LoadContext(context);
  __ LoadTaggedField(kInterpreterAccumulatorRegister, context,
                     Context::OffsetOfElementAt(index));
  __ JumpIfSmi(kInterpreterAccumulatorRegister, &done);
  __ JumpIfObjectTypeFast(kNotEqual, kInterpreterAccumulatorRegister,
                          CONTEXT_CELL_TYPE, &done, Label::kNear);
  // TODO(victorgomes): inline trivial constant value read from context cell.
  CallBuiltin<Builtin::kLoadFromContextCell>(
      kInterpreterAccumulatorRegister,  // heap number
      context,                          // context
      Smi::FromInt(index));             // slot
  __ Bind(&done);
}

void BaselineCompiler::VisitLdaImmutableCurrentContextSlot() {
  VisitLdaCurrentContextSlotNoCell();
}

void BaselineCompiler::VisitStaContextSlotNoCell() {
  Register value = WriteBarrierDescriptor::ValueRegister();
  Register context = WriteBarrierDescriptor::ObjectRegister();
  DCHECK(!AreAliased(value, context, kInterpreterAccumulatorRegister));
  __ Move(value, kInterpreterAccumulatorRegister);
  LoadRegister(context, 0);
  uint32_t index = ContextSlot(1);
  uint32_t depth = Uint(2);
  __ StaContextSlotNoCell(context, value, index, depth);
}

void BaselineCompiler::VisitStaCurrentContextSlotNoCell() {
  Register value = WriteBarrierDescriptor::ValueRegister();
  Register context = WriteBarrierDescriptor::ObjectRegister();
  DCHECK(!AreAliased(value, context, kInterpreterAccumulatorRegister));
  __ Move(value, kInterpreterAccumulatorRegister);
  __ LoadContext(context);
  __ StoreTaggedFieldWithWriteBarrier(
      context, Context::OffsetOfElementAt(ContextSlot(0)), value);
}

void BaselineCompiler::VisitStaContextSlot() {
  Register value = WriteBarrierDescriptor::ValueRegister();
  Register context = WriteBarrierDescriptor::ObjectRegister();
  DCHECK(!AreAliased(value, context, kInterpreterAccumulatorRegister));
  __ Move(value, kInterpreterAccumulatorRegister);
  LoadRegister(context, 0);
  SaveAccumulatorScope accumulator_scope(this, &basm_);
  CallBuiltin<Builtin::kStoreContextElementBaseline>(
      context,              // context
      value,                // value
      ContextSlotAsSmi(1),  // slot
      UintAsTagged(2));     // depth
}

void BaselineCompiler::VisitStaCurrentContextSlot() {
  Register value = WriteBarrierDescriptor::ValueRegister();
  DCHECK(!AreAliased(value, kInterpreterAccumulatorRegister));
  SaveAccumulatorScope accumulator_scope(this, &basm_);
  __ Move(value, kInterpreterAccumulatorRegister);
  CallBuiltin<Builtin::kStoreCurrentContextElementBaseline>(
      value,                 // value
      ContextSlotAsSmi(0));  // slot
}

void BaselineCompiler::VisitLdaLookupSlot() {
  CallRuntime(Runtime::kLoadLookupSlot, Constant<Name>(0));
}

void BaselineCompiler::VisitLdaLookupContextSlotNoCell() {
  CallBuiltin<Builtin::kLookupContextNoCellBaseline>(
      Constant<Name>(0), UintAsTagged(2), ContextSlotAsTagged(1));
}

void BaselineCompiler::VisitLdaLookupContextSlot() {
  CallBuiltin<Builtin::kLookupScriptContextBaseline>(
      Constant<Name>(0), UintAsTagged(2), ContextSlotAsTagged(1));
}

void BaselineCompiler::VisitLdaLookupGlobalSlot() {
  CallBuiltin<Builtin::kLookupGlobalICBaseline>(
      Constant<Name>(0), UintAsTagged(2), FeedbackSlotAsTagged(1));
}

void BaselineCompiler::VisitLdaLookupSlotInsideTypeof() {
  CallRuntime(Runtime::kLoadLookupSlotInsideTypeof, Constant<Name>(0));
}

void BaselineCompiler::VisitLdaLookupContextSlotNoCellInsideTypeof() {
  CallBuiltin<Builtin::kLookupContextNoCellInsideTypeofBaseline>(
      Constant<Name>(0), UintAsTagged(2), ContextSlotAsTagged(1));
}

void BaselineCompiler::VisitLdaLookupContextSlotInsideTypeof() {
  CallBuiltin<Builtin::kLookupContextInsideTypeofBaseline>(
      Constant<Name>(0), UintAsTagged(2), ContextSlotAsTagged(1));
}

void BaselineCompiler::VisitLdaLookupGlobalSlotInsideTypeof() {
  CallBuiltin<Builtin::kLookupGlobalICInsideTypeofBaseline>(
      Constant<Name>(0), UintAsTagged(2), FeedbackSlotAsTagged(1));
}

void BaselineCompiler::VisitStaLookupSlot() {
  uint32_t flags = Flag8(1);
  Runtime::FunctionId function_id;
  if (flags & interpreter::StoreLookupSlotFlags::LanguageModeBit::kMask) {
    function_id = Runtime::kStoreLookupSlot_Strict;
  } else if (flags &
             interpreter::StoreLookupSlotFlags::LookupHoistingModeBit::kMask) {
    function_id = Runtime::kStoreLookupSlot_SloppyHoisting;
  } else {
    function_id = Runtime::kStoreLookupSlot_Sloppy;
  }
  CallRuntime(function_id, Constant<Name>(0),    // name
              kInterpreterAccumulatorRegister);  // value
}

void BaselineCompiler::VisitLdar() {
  LoadRegister(kInterpreterAccumulatorRegister, 0);
}

void BaselineCompiler::VisitStar() {
  StoreRegister(0, kInterpreterAccumulatorRegister);
}

#define SHORT_STAR_VISITOR(Name, ...)                                         \
  void BaselineCompiler::Visit##Name() {                                      \
    __ StoreRegister(                                                         \
        interpreter::Register::FromShortStar(interpreter::Bytecode::k##Name), \
        kInterpreterAccumulatorRegister);                                     \
  }
SHORT_STAR_BYTECODE_LIST(SHORT_STAR_VISITOR)
#undef SHORT_STAR_VISITOR

void BaselineCompiler::VisitMov() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register scratch = scratch_scope.AcquireScratch();
  LoadRegister(scratch, 0);
  StoreRegister(1, scratch);
}

void BaselineCompiler::VisitGetNamedProperty() {
  if (allow_sparkplug_plus_) {
    CallBuiltin<Builtin::kLoadICUninitializedBaseline>(
        RegisterOperand(0),        // object
        Constant<Name>(1),         // name
        FeedbackSlotAsTagged(2));  // slot
  } else {
    CallBuiltin<Builtin::kLoadICGenericBaseline>(
        RegisterOperand(0),        // object
        Constant<Name>(1),         // name
        FeedbackSlotAsTagged(2));  // slot
  }
}

void BaselineCompiler::VisitGetNamedPropertyFromSuper() {
  __ LoadPrototype(
      LoadWithReceiverAndVectorDescriptor::LookupStartObjectRegister(),
      kInterpreterAccumulatorRegister);

  CallBuiltin<Builtin::kLoadSuperICBaseline>(
      RegisterOperand(0),  // object
      LoadWithReceiverAndVectorDescriptor::
          LookupStartObjectRegister(),  // lookup start
      Constant<Name>(1),                // name
      FeedbackSlotAsTagged(2));         // slot
}

void BaselineCompiler::VisitGetKeyedProperty() {
  CallBuiltin<Builtin::kKeyedLoadICBaseline>(
      RegisterOperand(0),               // object
      kInterpreterAccumulatorRegister,  // key
      FeedbackSlotAsTagged(1));         // slot
}

void BaselineCompiler::VisitGetEnumeratedKeyedProperty() {
  DCHECK(v8_flags.enable_enumerated_keyed_access_bytecode);
  CallBuiltin<Builtin::kEnumeratedKeyedLoadICBaseline>(
      RegisterOperand(0),               // object
      kInterpreterAccumulatorRegister,  // key
      RegisterOperand(1),               // enum index
      RegisterOperand(2),               // cache type
      FeedbackSlotAsTagged(3));         // slot
}

void BaselineCompiler::VisitLdaModuleVariable() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register scratch = scratch_scope.AcquireScratch();
  __ LoadContext(scratch);
  int cell_index = Int(0);
  int depth = Uint(1);
  __ LdaModuleVariable(scratch, cell_index, depth);
}

void BaselineCompiler::VisitStaModuleVariable() {
  int cell_index = Int(0);
  if (V8_UNLIKELY(cell_index < 0)) {
    // Not supported (probably never).
    CallRuntime(Runtime::kAbort,
                Smi::FromEnum(AbortReason::kUnsupportedModuleOperation));
    __ Trap();
  }
  Register value = WriteBarrierDescriptor::ValueRegister();
  Register scratch = WriteBarrierDescriptor::ObjectRegister();
  DCHECK(!AreAliased(value, scratch, kInterpreterAccumulatorRegister));
  __ Move(value, kInterpreterAccumulatorRegister);
  __ LoadContext(scratch);
  int depth = Uint(1);
  __ StaModuleVariable(scratch, value, cell_index, depth);
}

void BaselineCompiler::VisitGetPrivateField() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  LoadRegister(context, 0);

  __ LdaContextSlotNoCell(context, ContextSlot(1), Uint(2));

  CallBuiltin<Builtin::kKeyedLoadICBaseline>(
      RegisterOperand(3),               // object
      kInterpreterAccumulatorRegister,  // name
      FeedbackSlotAsTagged(4));         // slot
}

void BaselineCompiler::VisitSetPrivateField() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register context = scratch_scope.AcquireScratch();
  LoadRegister(context, 0);

  Register reg(context);
  __ LdaContextSlotNoCell(context, ContextSlot(1), Uint(2),
                          BaselineAssembler::CompressionMode::kDefault, reg);

  CallBuiltin<Builtin::kKeyedStoreICBaseline>(
      RegisterOperand(3),               // object
      reg,                              // symbol
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(4));         // slot
}

void BaselineCompiler::VisitSetPrototypeProperties() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register feedback_array = scratch_scope.AcquireScratch();
  LoadClosureFeedbackArray(feedback_array);

  CallRuntime(Runtime::kSetPrototypeProperties,
              // The object upon whose prototype boilerplate shall be applied
              kInterpreterAccumulatorRegister,
              // ObjectBoilerplateDescription whose properties will be merged in
              // to the above object
              Constant<ObjectBoilerplateDescription>(0),
              // Array of feedback cells. Needed to instantiate
              // ShareFunctionInfo(s) from the boilerplate
              feedback_array,
              // Index of the feedback cell of the first ShareFunctionInfo. We
              // may assume all other SFI to be tightly packed.
              FeedbackSlotAsSmi(1));
}

void BaselineCompiler::VisitSetNamedProperty() {
  // StoreIC is currently a base class for multiple property store operations
  // and contains mixed logic for named and keyed, set and define operations,
  // the paths are controlled by feedback.
  // TODO(v8:12548): refactor SetNamedIC as a subclass of StoreIC, which can be
  // called here.
  CallBuiltin<Builtin::kStoreICBaseline>(
      RegisterOperand(0),               // object
      Constant<Name>(1),                // name
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(2));         // slot
}

void BaselineCompiler::VisitDefineNamedOwnProperty() {
  CallBuiltin<Builtin::kDefineNamedOwnICBaseline>(
      RegisterOperand(0),               // object
      Constant<Name>(1),                // name
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(2));         // slot
}

void BaselineCompiler::VisitDefineNamedOwnPropertyInLiteral() {
  CallBuiltin<Builtin::kDefineNamedOwnInLiteralICBaseline>(
      RegisterOperand(0),               // object
      Constant<Name>(1),                // name
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(2));         // slot
}

void BaselineCompiler::VisitSetKeyedProperty() {
  // KeyedStoreIC is currently a base class for multiple keyed property store
  // operations and contains mixed logic for set and define operations,
  // the paths are controlled by feedback.
  // TODO(v8:12548): refactor SetKeyedIC as a subclass of KeyedStoreIC, which
  // can be called here.
  CallBuiltin<Builtin::kKeyedStoreICBaseline>(
      RegisterOperand(0),               // object
      RegisterOperand(1),               // key
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(2));         // slot
}

void BaselineCompiler::VisitDefineKeyedOwnProperty() {
  CallBuiltin<Builtin::kDefineKeyedOwnICBaseline>(
      RegisterOperand(0),               // object
      RegisterOperand(1),               // key
      kInterpreterAccumulatorRegister,  // value
      Flag8AsSmi(2),                    // flags
      FeedbackSlotAsTagged(3));         // slot
}

void BaselineCompiler::VisitStaInArrayLiteral() {
  CallBuiltin<Builtin::kStoreInArrayLiteralICBaseline>(
      RegisterOperand(0),               // object
      RegisterOperand(1),               // name
      kInterpreterAccumulatorRegister,  // value
      FeedbackSlotAsTagged(2));         // slot
}

void BaselineCompiler::VisitDefineKeyedOwnPropertyInLiteral() {
  // Here we should save the accumulator, since
  // DefineKeyedOwnPropertyInLiteral doesn't write the accumulator, but
  // Runtime::kDefineKeyedOwnPropertyInLiteral returns the value that we got
  // from the accumulator so this still works.
  CallRuntime(Runtime::kDefineKeyedOwnPropertyInLiteral,
              RegisterOperand(0),               // object
              RegisterOperand(1),               // name
              kInterpreterAccumulatorRegister,  // value
              Flag8AsSmi(2),                    // flags
              FeedbackVector(),                 // feedback vector
              FeedbackSlotAsTagged(3));         // slot
}

#ifdef V8_ENABLE_SPARKPLUG_PLUS
#define TYPED_BINOP_CASE(type, name, lhs_expr, rhs_expr)                      \
  case BinaryOperationFeedback::Type::k##type:                                \
    CallBuiltin<Builtin::k##name##_##type##_Baseline>(lhs_expr, rhs_expr,     \
                                                      feedback_index_offset); \
    break;

#define VISIT_TYPED_BINARY_OPERATION(TypedStubList, Name, GenericName, Lhs, \
                                     Rhs)                                   \
  using Feedback = BinaryOperationFeedback;                                 \
  auto feedback_index_offset =                                              \
      iterator().GetEmbeddedFeedbackOffset(kEmbeddedFeedbackOperandIndex);  \
  auto feedback_type =                                                      \
      Feedback::DecodeTypeIndex(static_cast<Feedback::TypeIndex>(           \
          EmbeddedFeedback(kEmbeddedFeedbackOperandIndex)));                \
  /* Use a lambda to discard the helper call for non-Smi operators. */      \
  if ([&](auto lhs, auto rhs) {                                             \
        if constexpr (std::is_same_v<decltype(rhs), Tagged<Smi>> &&         \
                      (IsInlineSmiArithmeticBinaryOperationSupported(       \
                           Operation::k##Name) ||                           \
                       IsInlineSmiBitwiseBinaryOperationSupported(          \
                           Operation::k##Name))) {                          \
          return TryEmitInlineSmiBinaryOperation<                           \
              Operation::k##Name, Builtin::k##Name##_SignedSmall_Baseline,  \
              Builtin::k##GenericName##_Generic_Baseline>(                  \
              feedback_type, feedback_index_offset, lhs, rhs);              \
        }                                                                   \
        return false;                                                       \
      }(Lhs, Rhs)) {                                                        \
    return;                                                                 \
  }                                                                         \
  if (allow_sparkplug_plus_) {                                              \
    switch (feedback_type) {                                                \
      TypedStubList(TYPED_BINOP_CASE, Name, Lhs, Rhs) default               \
          : CallBuiltin<Builtin::k##GenericName##_Generic_Baseline>(        \
                Lhs, Rhs, feedback_index_offset);                           \
      break;                                                                \
    }                                                                       \
  } else {                                                                  \
    CallBuiltin<Builtin::k##GenericName##_Generic_Baseline>(                \
        Lhs, Rhs, feedback_index_offset);                                   \
  }
#else
#define VISIT_TYPED_BINARY_OPERATION(TypedStubList, Name, GenericName, Lhs, \
                                     Rhs)                                   \
  auto feedback_index_offset =                                              \
      iterator().GetEmbeddedFeedbackOffset(kEmbeddedFeedbackOperandIndex);  \
  CallBuiltin<Builtin::k##GenericName##_Generic_Baseline>(                  \
      Lhs, Rhs, feedback_index_offset);
#endif  // V8_ENABLE_SPARKPLUG_PLUS

void BaselineCompiler::VisitAdd() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_ADD_STUB_LIST, Add, Add,
                               RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitAdd_StringConstant_Internalize() {
  using ASVariant = AddStringConstantAndInternalizeVariant;
  uint8_t flags = Flag8(2);
  const ASVariant as_variant = static_cast<ASVariant>(flags);
  DCHECK(as_variant == ASVariant::kLhsIsStringConstant ||
         as_variant == ASVariant::kRhsIsStringConstant);
  static constexpr auto kTargetL =
      Builtin::kAdd_LhsIsStringConstant_Internalize_Baseline;
  static constexpr auto kTargetR =
      Builtin::kAdd_RhsIsStringConstant_Internalize_Baseline;
  if (as_variant == ASVariant::kLhsIsStringConstant) {
    CallBuiltin<kTargetL>(RegisterOperand(0), kInterpreterAccumulatorRegister,
                          FeedbackSlot(1));
  } else {
    CallBuiltin<kTargetR>(RegisterOperand(0), kInterpreterAccumulatorRegister,
                          FeedbackSlot(1));
  }
}

void BaselineCompiler::VisitSub() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Subtract, Subtract,
                               RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitMul() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Multiply, Multiply,
                               RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitDiv() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Divide, Divide,
                               RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitMod() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Modulus, Modulus,
                               RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

template <Builtin kGenericBuiltin, typename LhsArg, typename RhsArg>
void BaselineCompiler::BuildExponentiate(LhsArg lhs, RhsArg rhs) {
  auto feedback_index_offset =
      iterator().GetEmbeddedFeedbackOffset(kEmbeddedFeedbackOperandIndex);
#ifdef V8_ENABLE_SPARKPLUG_PLUS
  if (allow_sparkplug_plus_) {
    using Feedback = BinaryOperationFeedback;
    switch (Feedback::DecodeTypeIndex(static_cast<Feedback::TypeIndex>(
        EmbeddedFeedback(kEmbeddedFeedbackOperandIndex)))) {
      case Feedback::Type::kNone:
        CallBuiltin<Builtin::kExponentiate_None_Baseline>(
            lhs, rhs, feedback_index_offset);
        return;
      case Feedback::Type::kSignedSmall:
      case Feedback::Type::kNumber:
        CallBuiltin<Builtin::kExponentiate_Number_Baseline>(
            lhs, rhs, feedback_index_offset);
        return;
      default:
        break;
    }
  }
#endif  // V8_ENABLE_SPARKPLUG_PLUS
  CallBuiltin<kGenericBuiltin>(lhs, rhs, feedback_index_offset);
}

void BaselineCompiler::VisitExp() {
  BuildExponentiate<Builtin::kExponentiate_Generic_Baseline>(
      RegisterOperand(0), kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitBitwiseOr() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, BitwiseOr,
                               BitwiseOr, RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitBitwiseXor() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, BitwiseXor,
                               BitwiseXor, RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitBitwiseAnd() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, BitwiseAnd,
                               BitwiseAnd, RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitShiftLeft() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, ShiftLeft,
                               ShiftLeft, RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitShiftRight() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, ShiftRight,
                               ShiftRight, RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitShiftRightLogical() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, ShiftRightLogical,
                               ShiftRightLogical, RegisterOperand(0),
                               kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitAddSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_ADD_STUB_LIST, Add, AddSmi,
                               kInterpreterAccumulatorRegister, IntAsSmi(0));
}

void BaselineCompiler::VisitSubSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Subtract, SubtractSmi,
                               kInterpreterAccumulatorRegister, IntAsSmi(0));
}

void BaselineCompiler::VisitMulSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Multiply, MultiplySmi,
                               kInterpreterAccumulatorRegister, IntAsSmi(0));
}

void BaselineCompiler::VisitDivSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Divide, DivideSmi,
                               kInterpreterAccumulatorRegister, IntAsSmi(0));
}

void BaselineCompiler::VisitModSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BINOP_STUB_LIST, Modulus, ModulusSmi,
                               kInterpreterAccumulatorRegister, IntAsSmi(0));
}

void BaselineCompiler::VisitExpSmi() {
  BuildExponentiate<Builtin::kExponentiateSmi_Generic_Baseline>(
      kInterpreterAccumulatorRegister, IntAsSmi(0));
}

void BaselineCompiler::VisitBitwiseOrSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, BitwiseOr,
                               BitwiseOrSmi, kInterpreterAccumulatorRegister,
                               IntAsSmi(0));
}

void BaselineCompiler::VisitBitwiseXorSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, BitwiseXor,
                               BitwiseXorSmi, kInterpreterAccumulatorRegister,
                               IntAsSmi(0));
}

void BaselineCompiler::VisitBitwiseAndSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, BitwiseAnd,
                               BitwiseAndSmi, kInterpreterAccumulatorRegister,
                               IntAsSmi(0));
}

void BaselineCompiler::VisitShiftLeftSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, ShiftLeft,
                               ShiftLeftSmi, kInterpreterAccumulatorRegister,
                               IntAsSmi(0));
}

void BaselineCompiler::VisitShiftRightSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, ShiftRight,
                               ShiftRightSmi, kInterpreterAccumulatorRegister,
                               IntAsSmi(0));
}

void BaselineCompiler::VisitShiftRightLogicalSmi() {
  VISIT_TYPED_BINARY_OPERATION(TYPED_BITWISE_BINOP_STUB_LIST, ShiftRightLogical,
                               ShiftRightLogicalSmi,
                               kInterpreterAccumulatorRegister, IntAsSmi(0));
}

#ifdef V8_ENABLE_SPARKPLUG_PLUS
#undef TYPED_BINOP_CASE
#endif  // V8_ENABLE_SPARKPLUG_PLUS
#undef VISIT_TYPED_BINARY_OPERATION

#ifdef V8_ENABLE_SPARKPLUG_PLUS
template <Operation kOperation, Builtin kSmiBuiltin, Builtin kGenericBuiltin>
bool BaselineCompiler::TryEmitInlineSmiBinaryOperation(
    BinaryOperationFeedback::Type feedback_type, int feedback_index_offset,
    Register lhs, Tagged<Smi> rhs) {
  if constexpr (!IsInlineSmiArithmeticBinaryOperationSupported(kOperation) &&
                !IsInlineSmiBitwiseBinaryOperationSupported(kOperation)) {
    return false;
  }
  if (!v8_flags.sparkplug_inline_smi ||
      feedback_type != BinaryOperationFeedback::Type::kSignedSmall) {
    return false;
  }

  DCHECK_EQ(lhs, kInterpreterAccumulatorRegister);
  ASM_CODE_COMMENT_STRING(&masm_, "inlined Smi binary immediate fast path");
  Label slow, done;
  __ JumpIfNotSmi(lhs, &slow, Label::kNear);
  if constexpr (IsInlineSmiArithmeticBinaryOperationSupported(kOperation)) {
    __ SmiAddSubAndJumpIfOverflow(kInterpreterAccumulatorRegister, lhs, rhs,
                                  kOperation, &slow, Label::kNear);
  } else if constexpr (IsInlineSmiBitwiseBinaryOperationSupported(kOperation)) {
    __ SmiBitwiseOp(lhs, rhs, kOperation);
  } else {
    UNREACHABLE();
  }
  __ Jump(&done, Label::kNear);

  __ Bind(&slow);
  if (allow_sparkplug_plus_) {
    CallBuiltin<kSmiBuiltin>(lhs, rhs, feedback_index_offset);
  } else {
    CallBuiltin<kGenericBuiltin>(lhs, rhs, feedback_index_offset);
  }
  __ Bind(&done);
  return true;
}

template <Operation kOperation, Builtin kSmiBuiltin, Builtin kGenericBuiltin>
bool BaselineCompiler::TryEmitInlineSmiUnary(
    BinaryOperationFeedback::Type feedback_type, int feedback_index_offset) {
  static_assert(kOperation == Operation::kIncrement ||
                kOperation == Operation::kDecrement);
  if (!v8_flags.sparkplug_inline_smi) {
    return false;
  }
  if (feedback_type != BinaryOperationFeedback::Type::kSignedSmall) {
    return false;
  }

  ASM_CODE_COMMENT_STRING(&masm_, "inlined Smi unary fast path");
  constexpr int kDelta = kOperation == Operation::kIncrement ? 1 : -1;
  Label slow, done;
  __ JumpIfNotSmi(kInterpreterAccumulatorRegister, &slow, Label::kNear);
  // Smi overflow bails out so that the stub records kNumber for the patcher.
  __ SmiAddConstantAndJumpIfOverflow(kInterpreterAccumulatorRegister, kDelta,
                                     &slow, Label::kNear);
  __ Jump(&done);

  __ Bind(&slow);
  if (allow_sparkplug_plus_) {
    CallBuiltin<kSmiBuiltin>(kInterpreterAccumulatorRegister,
                             feedback_index_offset);
  } else {
    CallBuiltin<kGenericBuiltin>(kInterpreterAccumulatorRegister,
                                 feedback_index_offset);
  }
  __ Bind(&done);

  return true;
}
#endif  // V8_ENABLE_SPARKPLUG_PLUS

// Inc/Dec/Negate/BitwiseNot are single-operand bytecodes; the embedded
// feedback lives at kUnaryEmbeddedFeedbackOperandIndex (unlike binop/compare
// bytecodes, which use kEmbeddedFeedbackOperandIndex).
#ifdef V8_ENABLE_SPARKPLUG_PLUS
#define TYPED_UNOP_CASE(type, name)                              \
  case BinaryOperationFeedback::Type::k##type:                   \
    CallBuiltin<Builtin::k##name##_##type##_Baseline>(           \
        kInterpreterAccumulatorRegister, feedback_index_offset); \
    break;

#define VISIT_TYPED_UNARY_OPERATION(TypedStubList, Name)                 \
  using Feedback = BinaryOperationFeedback;                              \
  auto feedback_index_offset = iterator().GetEmbeddedFeedbackOffset(     \
      kUnaryEmbeddedFeedbackOperandIndex);                               \
  auto feedback_type =                                                   \
      Feedback::DecodeTypeIndex(static_cast<Feedback::TypeIndex>(        \
          EmbeddedFeedback(kUnaryEmbeddedFeedbackOperandIndex)));        \
  if constexpr (Operation::k##Name == Operation::kIncrement ||           \
                Operation::k##Name == Operation::kDecrement) {           \
    if (TryEmitInlineSmiUnary<Operation::k##Name,                        \
                              Builtin::k##Name##_SignedSmall_Baseline,   \
                              Builtin::k##Name##_Generic_Baseline>(      \
            feedback_type, feedback_index_offset)) {                     \
      return;                                                            \
    }                                                                    \
  }                                                                      \
  if (allow_sparkplug_plus_) {                                           \
    switch (feedback_type) {                                             \
      TypedStubList(TYPED_UNOP_CASE, Name) default                       \
          : CallBuiltin<Builtin::k##Name##_Generic_Baseline>(            \
                kInterpreterAccumulatorRegister, feedback_index_offset); \
      break;                                                             \
    }                                                                    \
  } else {                                                               \
    CallBuiltin<Builtin::k##Name##_Generic_Baseline>(                    \
        kInterpreterAccumulatorRegister, feedback_index_offset);         \
  }
#else
#define VISIT_TYPED_UNARY_OPERATION(TypedStubList, Name)             \
  auto feedback_index_offset = iterator().GetEmbeddedFeedbackOffset( \
      kUnaryEmbeddedFeedbackOperandIndex);                           \
  CallBuiltin<Builtin::k##Name##_Generic_Baseline>(                  \
      kInterpreterAccumulatorRegister, feedback_index_offset);
#endif  // V8_ENABLE_SPARKPLUG_PLUS

void BaselineCompiler::VisitInc() {
  VISIT_TYPED_UNARY_OPERATION(TYPED_UNARY_STUB_LIST, Increment);
}

void BaselineCompiler::VisitDec() {
  VISIT_TYPED_UNARY_OPERATION(TYPED_UNARY_STUB_LIST, Decrement);
}

void BaselineCompiler::VisitNegate() {
  VISIT_TYPED_UNARY_OPERATION(TYPED_NEGATE_STUB_LIST, Negate);
}

void BaselineCompiler::VisitBitwiseNot() {
  VISIT_TYPED_UNARY_OPERATION(TYPED_UNARY_STUB_LIST, BitwiseNot);
}

#ifdef V8_ENABLE_SPARKPLUG_PLUS
#undef TYPED_UNOP_CASE
#endif  // V8_ENABLE_SPARKPLUG_PLUS
#undef VISIT_TYPED_UNARY_OPERATION

void BaselineCompiler::VisitToBooleanLogicalNot() {
  SelectBooleanConstant(kInterpreterAccumulatorRegister,
                        [&](Label* if_true, Label::Distance distance) {
                          JumpIfToBoolean(false, if_true, distance);
                        });
}

void BaselineCompiler::VisitLogicalNot() {
  SelectBooleanConstant(kInterpreterAccumulatorRegister,
                        [&](Label* if_true, Label::Distance distance) {
                          __ JumpIfRoot(kInterpreterAccumulatorRegister,
                                        RootIndex::kFalseValue, if_true,
                                        distance);
                        });
}

void BaselineCompiler::VisitTypeOf() {
  CallBuiltin<Builtin::kTypeof_Baseline>(kInterpreterAccumulatorRegister,
                                         FeedbackSlot(0));
}

void BaselineCompiler::VisitDeletePropertyStrict() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register scratch = scratch_scope.AcquireScratch();
  __ Move(scratch, kInterpreterAccumulatorRegister);
  CallBuiltin<Builtin::kDeleteProperty>(RegisterOperand(0), scratch,
                                        Smi::FromEnum(LanguageMode::kStrict));
}

void BaselineCompiler::VisitDeletePropertySloppy() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register scratch = scratch_scope.AcquireScratch();
  __ Move(scratch, kInterpreterAccumulatorRegister);
  CallBuiltin<Builtin::kDeleteProperty>(RegisterOperand(0), scratch,
                                        Smi::FromEnum(LanguageMode::kSloppy));
}

void BaselineCompiler::VisitGetSuperConstructor() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register prototype = scratch_scope.AcquireScratch();
  __ LoadPrototype(prototype, kInterpreterAccumulatorRegister);
  StoreRegister(0, prototype);
}

void BaselineCompiler::VisitFindNonDefaultConstructorOrConstruct() {
  SaveAccumulatorScope accumulator_scope(this, &basm_);
  CallBuiltin<Builtin::kFindNonDefaultConstructorOrConstruct>(
      RegisterOperand(0), RegisterOperand(1));
  StoreRegisterPair(2, kReturnRegister0, kReturnRegister1);
}

namespace {
constexpr Builtin ConvertReceiverModeToCompactBuiltin(
    ConvertReceiverMode mode) {
  switch (mode) {
    case ConvertReceiverMode::kAny:
      return Builtin::kCall_ReceiverIsAny_Baseline_Compact;
    case ConvertReceiverMode::kNullOrUndefined:
      return Builtin::kCall_ReceiverIsNullOrUndefined_Baseline_Compact;
    case ConvertReceiverMode::kNotNullOrUndefined:
      return Builtin::kCall_ReceiverIsNotNullOrUndefined_Baseline_Compact;
  }
  UNREACHABLE();
}
constexpr Builtin ConvertReceiverModeToBuiltin(ConvertReceiverMode mode) {
  switch (mode) {
    case ConvertReceiverMode::kAny:
      return Builtin::kCall_ReceiverIsAny_Baseline;
    case ConvertReceiverMode::kNullOrUndefined:
      return Builtin::kCall_ReceiverIsNullOrUndefined_Baseline;
    case ConvertReceiverMode::kNotNullOrUndefined:
      return Builtin::kCall_ReceiverIsNotNullOrUndefined_Baseline;
  }
  UNREACHABLE();
}
}  // namespace

template <ConvertReceiverMode kMode, typename... Args>
void BaselineCompiler::BuildCall(uint32_t slot, uint32_t arg_count,
                                 Args... args) {
  uint32_t bitfield;
  if (CallTrampoline_Baseline_CompactDescriptor::EncodeBitField(arg_count, slot,
                                                                &bitfield)) {
    CallBuiltin<ConvertReceiverModeToCompactBuiltin(kMode)>(
        RegisterOperand(0),  // kFunction
        bitfield,            // kActualArgumentsCount | kSlot
        args...);            // Arguments
  } else {
    CallBuiltin<ConvertReceiverModeToBuiltin(kMode)>(
        RegisterOperand(0),  // kFunction
        arg_count,           // kActualArgumentsCount
        slot,                // kSlot
        args...);            // Arguments
  }
}

void BaselineCompiler::VisitCallAnyReceiver() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);
  uint32_t arg_count = args.register_count();
  BuildCall<ConvertReceiverMode::kAny>(FeedbackSlot(3), arg_count, args);
}

void BaselineCompiler::VisitCallProperty() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);
  uint32_t arg_count = args.register_count();
  BuildCall<ConvertReceiverMode::kNotNullOrUndefined>(FeedbackSlot(3),
                                                      arg_count, args);
}

void BaselineCompiler::VisitCallProperty0() {
  BuildCall<ConvertReceiverMode::kNotNullOrUndefined>(
      FeedbackSlot(2), JSParameterCount(0), RegisterOperand(1));
}

void BaselineCompiler::VisitCallProperty1() {
  BuildCall<ConvertReceiverMode::kNotNullOrUndefined>(
      FeedbackSlot(3), JSParameterCount(1), RegisterOperand(1),
      RegisterOperand(2));
}

void BaselineCompiler::VisitCallProperty2() {
  BuildCall<ConvertReceiverMode::kNotNullOrUndefined>(
      FeedbackSlot(4), JSParameterCount(2), RegisterOperand(1),
      RegisterOperand(2), RegisterOperand(3));
}

void BaselineCompiler::VisitCallUndefinedReceiver() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);
  uint32_t arg_count = JSParameterCount(args.register_count());
  BuildCall<ConvertReceiverMode::kNullOrUndefined>(
      FeedbackSlot(3), arg_count, RootIndex::kUndefinedValue, args);
}

void BaselineCompiler::VisitCallUndefinedReceiver0() {
  BuildCall<ConvertReceiverMode::kNullOrUndefined>(
      FeedbackSlot(1), JSParameterCount(0), RootIndex::kUndefinedValue);
}

void BaselineCompiler::VisitCallUndefinedReceiver1() {
  BuildCall<ConvertReceiverMode::kNullOrUndefined>(
      FeedbackSlot(2), JSParameterCount(1), RootIndex::kUndefinedValue,
      RegisterOperand(1));
}

void BaselineCompiler::VisitCallUndefinedReceiver2() {
  BuildCall<ConvertReceiverMode::kNullOrUndefined>(
      FeedbackSlot(3), JSParameterCount(2), RootIndex::kUndefinedValue,
      RegisterOperand(1), RegisterOperand(2));
}

void BaselineCompiler::VisitCallWithSpread() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);

  // Do not push the spread argument
  interpreter::Register spread_register = args.last_register();
  args = args.Truncate(args.register_count() - 1);

  uint32_t arg_count = args.register_count();

  CallBuiltin<Builtin::kCallWithSpread_Baseline>(
      RegisterOperand(0),  // kFunction
      arg_count,           // kActualArgumentsCount
      spread_register,     // kSpread
      FeedbackSlot(3),     // kSlot
      args);
}

void BaselineCompiler::VisitCallRuntime() {
  CallRuntime(iterator().GetRuntimeIdOperand(0),
              iterator().GetRegisterListOperand(1));
}

void BaselineCompiler::VisitCallRuntimeForPair() {
  auto builtin = iterator().GetRuntimeIdOperand(0);
  switch (builtin) {
    case Runtime::kLoadLookupSlotForCall: {
      // TODO(olivf) Once we have more builtins to support here we should find
      // out how to do this generically.
      auto in = iterator().GetRegisterListOperand(1);
      auto out = iterator().GetRegisterPairOperand(3);
      BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
      Register out_reg = scratch_scope.AcquireScratch();
      __ RegisterFrameAddress(out.first, out_reg);
      DCHECK_EQ(in.register_count(), 1);
      CallRuntime(Runtime::kLoadLookupSlotForCall_Baseline, in.first_register(),
                  out_reg);
      break;
    }
    default:
      UNREACHABLE();
  }
}

void BaselineCompiler::VisitCallJSRuntime() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);
  uint32_t arg_count = JSParameterCount(args.register_count());

  // Load context for LoadNativeContextSlot.
  __ LoadContext(kContextRegister);
  __ LoadNativeContextSlot(kJavaScriptCallTargetRegister,
                           iterator().GetNativeContextIndexOperand(0));
  CallBuiltin<Builtin::kCall_ReceiverIsNullOrUndefined>(
      kJavaScriptCallTargetRegister,  // kFunction
      arg_count,                      // kActualArgumentsCount
      RootIndex::kUndefinedValue,     // kReceiver
      args);
}

void BaselineCompiler::VisitInvokeIntrinsic() {
  Runtime::FunctionId intrinsic_id = iterator().GetIntrinsicIdOperand(0);
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);
  switch (intrinsic_id) {
#define CASE(Name, ...)         \
  case Runtime::kInline##Name:  \
    VisitIntrinsic##Name(args); \
    break;
    INTRINSICS_LIST(CASE)
#undef CASE

    default:
      UNREACHABLE();
  }
}

void BaselineCompiler::VisitIntrinsicCopyDataProperties(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kCopyDataProperties>(args);
}

void BaselineCompiler::
    VisitIntrinsicCopyDataPropertiesWithExcludedPropertiesOnStack(
        interpreter::RegisterList args) {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register rscratch = scratch_scope.AcquireScratch();
  // Use an offset from args[0] instead of args[1] to pass a valid "end of"
  // pointer in the case where args.register_count() == 1.
  basm_.RegisterFrameAddress(interpreter::Register(args[0].index() + 1),
                             rscratch);
  CallBuiltin<Builtin::kCopyDataPropertiesWithExcludedPropertiesOnStack>(
      args[0], args.register_count() - 1, rscratch);
}

void BaselineCompiler::VisitIntrinsicCreateIterResultObject(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kCreateIterResultObject>(args);
}

void BaselineCompiler::VisitIntrinsicCreateAsyncFromSyncIterator(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kCreateAsyncFromSyncIteratorBaseline>(args[0]);
}

void BaselineCompiler::VisitIntrinsicCreateJSGeneratorObject(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kCreateGeneratorObject>(args);
}

void BaselineCompiler::VisitIntrinsicGeneratorGetResumeMode(
    interpreter::RegisterList args) {
  __ LoadRegister(kInterpreterAccumulatorRegister, args[0]);
  __ LoadTaggedField(kInterpreterAccumulatorRegister,
                     kInterpreterAccumulatorRegister,
                     offsetof(JSGeneratorObject, resume_mode_));
}

void BaselineCompiler::VisitIntrinsicGeneratorClose(
    interpreter::RegisterList args) {
  __ LoadRegister(kInterpreterAccumulatorRegister, args[0]);
  __ StoreTaggedSignedField(kInterpreterAccumulatorRegister,
                            offsetof(JSGeneratorObject, continuation_),
                            Smi::FromInt(JSGeneratorObject::kGeneratorClosed));
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);
}

void BaselineCompiler::VisitIntrinsicGetImportMetaObject(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kGetImportMetaObjectBaseline>();
}

void BaselineCompiler::VisitIntrinsicAsyncFunctionAwait(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncFunctionAwait>(args);
}

void BaselineCompiler::VisitIntrinsicAsyncFunctionEnter(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncFunctionEnter>(args);
}

void BaselineCompiler::VisitIntrinsicAsyncFunctionReject(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncFunctionReject>(args);
}

void BaselineCompiler::VisitIntrinsicAsyncFunctionResolve(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncFunctionResolve>(args);
}

void BaselineCompiler::VisitIntrinsicGeneratorYieldResult(
    interpreter::RegisterList args) {
  Register generator = WriteBarrierDescriptor::ObjectRegister();
  DCHECK(!AreAliased(generator, kInterpreterAccumulatorRegister));

  Label allocate, done;

  __ LoadRegister(generator, args[1]);  // generator

  // Check whether the caller asked to skip result allocation
  // (resume_mode_ == kNextTrySkipAlloc).
  __ LoadTaggedField(kInterpreterAccumulatorRegister, generator,
                     offsetof(JSGeneratorObject, resume_mode_));
  __ JumpIfSmi(kNotEqual, kInterpreterAccumulatorRegister,
               Smi::FromInt(JSGeneratorObject::kNextTrySkipAlloc), &allocate);

  // Skip allocation: ack handshake and return bare value.
  __ StoreTaggedSignedField(generator,
                            offsetof(JSGeneratorObject, resume_mode_),
                            Smi::FromInt(JSGeneratorObject::kNextAllocSkipped));
  __ LoadRegister(kInterpreterAccumulatorRegister, args[0]);  // value
  __ Jump(&done);

  __ Bind(&allocate);
  CallBuiltin<Builtin::kCreateIterResultObject>(args[0],
                                                RootIndex::kFalseValue);

  __ Bind(&done);
}

void BaselineCompiler::VisitIntrinsicAsyncGeneratorAwait(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncGeneratorAwait>(args);
}

void BaselineCompiler::VisitIntrinsicAsyncGeneratorReject(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncGeneratorReject>(args);
}

void BaselineCompiler::VisitIntrinsicAsyncGeneratorResolve(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncGeneratorResolve>(args);
}

void BaselineCompiler::VisitIntrinsicAsyncGeneratorYieldWithAwait(
    interpreter::RegisterList args) {
  CallBuiltin<Builtin::kAsyncGeneratorYieldWithAwait>(args);
}

void BaselineCompiler::VisitConstruct() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);
  uint32_t arg_count = JSParameterCount(args.register_count());
  CallBuiltin<Builtin::kConstruct_Baseline>(
      RegisterOperand(0),               // kFunction
      kInterpreterAccumulatorRegister,  // kNewTarget
      arg_count,                        // kActualArgumentsCount
      FeedbackSlot(3),                  // kSlot
      RootIndex::kUndefinedValue,       // kReceiver
      args);
}

void BaselineCompiler::VisitConstructWithSpread() {
  interpreter::RegisterList args = iterator().GetRegisterListOperand(1);

  // Do not push the spread argument
  interpreter::Register spread_register = args.last_register();
  args = args.Truncate(args.register_count() - 1);

  uint32_t arg_count = JSParameterCount(args.register_count());

  using Descriptor =
      CallInterfaceDescriptorFor<Builtin::kConstructWithSpread_Baseline>::type;
  Register new_target =
      Descriptor::GetRegisterParameter(Descriptor::kNewTarget);
  __ Move(new_target, kInterpreterAccumulatorRegister);

  CallBuiltin<Builtin::kConstructWithSpread_Baseline>(
      RegisterOperand(0),          // kFunction
      new_target,                  // kNewTarget
      arg_count,                   // kActualArgumentsCount
      spread_register,             // kSpread
      FeedbackSlotAsTagged(3),     // kSlot
      RootIndex::kUndefinedValue,  // kReceiver
      args);
}

void BaselineCompiler::VisitConstructForwardAllArgs() {
  using Descriptor = CallInterfaceDescriptorFor<
      Builtin::kConstructForwardAllArgs_Baseline>::type;
  Register new_target =
      Descriptor::GetRegisterParameter(Descriptor::kNewTarget);
  __ Move(new_target, kInterpreterAccumulatorRegister);

  CallBuiltin<Builtin::kConstructForwardAllArgs_Baseline>(
      RegisterOperand(0),        // kFunction
      new_target,                // kNewTarget
      FeedbackSlotAsTagged(1));  // kSlot
}

#ifdef V8_ENABLE_SPARKPLUG_PLUS
std::optional<BaselineCompiler::CompareBranchCandidate>
BaselineCompiler::GetCompareBranchCandidate() {
#ifdef V8_TRACE_UNOPTIMIZED
  if (v8_flags.trace_baseline_exec) return std::nullopt;
#endif
#ifdef V8_DUMPLING
  if (v8_flags.sparkplug_dumping) return std::nullopt;
#endif
  if (v8_flags.slow_debug_code) return std::nullopt;

  DisallowGarbageCollection no_gc;
  interpreter::BytecodeArrayIterator next_iterator = iterator().Clone(no_gc);
  next_iterator.Advance();
  switch (next_iterator.current_bytecode()) {
    case interpreter::Bytecode::kJumpIfTrue:
    case interpreter::Bytecode::kJumpIfTrueConstant:
      return CompareBranchCandidate{next_iterator.GetJumpTargetOffset(),
                                    next_iterator.next_offset()};
    case interpreter::Bytecode::kJumpIfFalse:
    case interpreter::Bytecode::kJumpIfFalseConstant:
      return CompareBranchCandidate{next_iterator.next_offset(),
                                    next_iterator.GetJumpTargetOffset()};
    default:
      return std::nullopt;
  }
}

template <Operation kOperation, Builtin kSmiBuiltin, Builtin kGenericBuiltin>
bool BaselineCompiler::TryEmitInlineSmiCompare(
    CompareOperationFeedback::Type feedback_type, int feedback_index_offset) {
  static_assert(IsComparisonOperation(kOperation));
  if (!v8_flags.sparkplug_inline_smi) {
    return false;
  }
  if (feedback_type != CompareOperationFeedback::Type::kSignedSmall) {
    return false;
  }

  ASM_CODE_COMMENT_STRING(&masm_, "inlined Smi compare fast path");
  Label slow, done, if_true;
  std::optional<CompareBranchCandidate> candidate = GetCompareBranchCandidate();

  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register lhs = scratch_scope.AcquireScratch();
  __ Move(lhs, RegisterOperand(0));
  if constexpr (kOperation == Operation::kEqual ||
                kOperation == Operation::kStrictEqual) {
    // Equal Smis have identical tagged values, so check lhs first and let a
    // tagged-equal hit return true without checking rhs. Only the not-equal
    // edge needs to verify rhs before returning false.
    __ JumpIfNotSmi(lhs, &slow, Label::kNear);
  } else {
    __ JumpIfNotBothSmi(lhs, kInterpreterAccumulatorRegister, &slow,
                        Label::kNear);
  }

  auto jump_if_true = [&](Label* true_target, Label::Distance distance) {
    if constexpr (kOperation == Operation::kEqual ||
                  kOperation == Operation::kStrictEqual) {
      __ JumpIfTagged(kEqual, lhs, kInterpreterAccumulatorRegister, true_target,
                      distance);
      // Neither path writes the boolean result before this check, so the
      // accumulator still holds the rhs on the path to `slow`.
      __ JumpIfNotSmi(kInterpreterAccumulatorRegister, &slow, Label::kNear);
    } else if constexpr (kOperation == Operation::kLessThan) {
      __ JumpIfTagged(kLessThan, lhs, kInterpreterAccumulatorRegister,
                      true_target, distance);
    } else if constexpr (kOperation == Operation::kLessThanOrEqual) {
      __ JumpIfTagged(kLessThanEqual, lhs, kInterpreterAccumulatorRegister,
                      true_target, distance);
    } else if constexpr (kOperation == Operation::kGreaterThan) {
      __ JumpIfTagged(kLessThan, kInterpreterAccumulatorRegister, lhs,
                      true_target, distance);
    } else {
      static_assert(kOperation == Operation::kGreaterThanOrEqual);
      __ JumpIfTagged(kLessThanEqual, kInterpreterAccumulatorRegister, lhs,
                      true_target, distance);
    }
  };

  if (candidate) {
    jump_if_true(&if_true, Label::kNear);
    __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
    __ Jump(EnsureLabel(candidate->false_offset));

    __ Bind(&if_true);
    __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
    __ Jump(EnsureLabel(candidate->true_offset));
  } else {
    SelectBooleanConstant(kInterpreterAccumulatorRegister, jump_if_true);
    __ Jump(&done);
  }

  __ Bind(&slow);
  if (allow_sparkplug_plus_) {
    CallBuiltin<kSmiBuiltin>(RegisterOperand(0),
                             kInterpreterAccumulatorRegister,
                             feedback_index_offset);
  } else {
    CallBuiltin<kGenericBuiltin>(RegisterOperand(0),
                                 kInterpreterAccumulatorRegister,
                                 feedback_index_offset);
  }
  __ Bind(&done);
  return true;
}
#endif  // V8_ENABLE_SPARKPLUG_PLUS

#ifdef V8_ENABLE_SPARKPLUG_PLUS
#define TYPED_COMPARE_CASE(type, name)                       \
  case CompareOperationFeedback::Type::k##type:              \
    CallBuiltin<Builtin::k##name##_##type##_Baseline>(       \
        RegisterOperand(0), kInterpreterAccumulatorRegister, \
        feedback_index_offset);                              \
    break;

#define VISIT_TYPED_COMPARE_OPERATION(TypedStubList, Name)                 \
  using Feedback = CompareOperationFeedback;                               \
  auto feedback_index_offset =                                             \
      iterator().GetEmbeddedFeedbackOffset(kEmbeddedFeedbackOperandIndex); \
  auto feedback_type =                                                     \
      Feedback::DecodeTypeIndex(static_cast<Feedback::TypeIndex>(          \
          EmbeddedFeedback(kEmbeddedFeedbackOperandIndex)));               \
  if (TryEmitInlineSmiCompare<Operation::k##Name,                          \
                              Builtin::k##Name##_SignedSmall_Baseline,     \
                              Builtin::k##Name##_Generic_Baseline>(        \
          feedback_type, feedback_index_offset)) {                         \
    return;                                                                \
  }                                                                        \
  if (allow_sparkplug_plus_) {                                             \
    switch (feedback_type) {                                               \
      TypedStubList(TYPED_COMPARE_CASE, Name) default                      \
          : CallBuiltin<Builtin::k##Name##_Generic_Baseline>(              \
                RegisterOperand(0), kInterpreterAccumulatorRegister,       \
                feedback_index_offset);                                    \
      break;                                                               \
    }                                                                      \
  } else {                                                                 \
    CallBuiltin<Builtin::k##Name##_Generic_Baseline>(                      \
        RegisterOperand(0), kInterpreterAccumulatorRegister,               \
        feedback_index_offset);                                            \
  }
#else
#define VISIT_TYPED_COMPARE_OPERATION(TypedStubList, Name)                 \
  auto feedback_index_offset =                                             \
      iterator().GetEmbeddedFeedbackOffset(kEmbeddedFeedbackOperandIndex); \
  CallBuiltin<Builtin::k##Name##_Generic_Baseline>(                        \
      RegisterOperand(0), kInterpreterAccumulatorRegister,                 \
      feedback_index_offset);
#endif  // V8_ENABLE_SPARKPLUG_PLUS

void BaselineCompiler::VisitTestEqual() {
  VISIT_TYPED_COMPARE_OPERATION(TYPED_EQUAL_STUB_LIST, Equal)
}

void BaselineCompiler::VisitTestEqualStrict() {
  VISIT_TYPED_COMPARE_OPERATION(TYPED_STRICTEQUAL_STUB_LIST, StrictEqual)
}

void BaselineCompiler::VisitTestLessThan() {
  VISIT_TYPED_COMPARE_OPERATION(TYPED_RELATIONAL_COMPARE_STUB_LIST, LessThan)
}

void BaselineCompiler::VisitTestGreaterThan() {
  VISIT_TYPED_COMPARE_OPERATION(TYPED_RELATIONAL_COMPARE_STUB_LIST, GreaterThan)
}

void BaselineCompiler::VisitTestLessThanOrEqual() {
  VISIT_TYPED_COMPARE_OPERATION(TYPED_RELATIONAL_COMPARE_STUB_LIST,
                                LessThanOrEqual)
}

void BaselineCompiler::VisitTestGreaterThanOrEqual() {
  VISIT_TYPED_COMPARE_OPERATION(TYPED_RELATIONAL_COMPARE_STUB_LIST,
                                GreaterThanOrEqual)
}
#ifdef V8_ENABLE_SPARKPLUG_PLUS
#undef TYPED_COMPARE_CASE
#endif  // V8_ENABLE_SPARKPLUG_PLUS
#undef VISIT_TYPED_COMPARE_OPERATION

void BaselineCompiler::VisitTestReferenceEqual() {
  SelectBooleanConstant(
      kInterpreterAccumulatorRegister,
      [&](Label* is_true, Label::Distance distance) {
        __ JumpIfTagged(kEqual, __ RegisterFrameOperand(RegisterOperand(0)),
                        kInterpreterAccumulatorRegister, is_true, distance);
      });
}

void BaselineCompiler::VisitTestInstanceOf() {
  using Descriptor =
      CallInterfaceDescriptorFor<Builtin::kInstanceOf_Baseline>::type;
  Register callable = Descriptor::GetRegisterParameter(Descriptor::kRight);
  __ Move(callable, kInterpreterAccumulatorRegister);

  CallBuiltin<Builtin::kInstanceOf_Baseline>(RegisterOperand(0),  // object
                                             callable,            // callable
                                             FeedbackSlot(1));    // slot
}

void BaselineCompiler::VisitTestIn() {
  CallBuiltin<Builtin::kKeyedHasICBaseline>(
      kInterpreterAccumulatorRegister,  // object
      RegisterOperand(0),               // name
      FeedbackSlotAsTagged(1));         // slot
}

void BaselineCompiler::VisitTestUndetectable() {
  Label done, is_smi, not_undetectable;
  __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);

  Register map_bit_field = kInterpreterAccumulatorRegister;
  __ LoadMap(map_bit_field, kInterpreterAccumulatorRegister);
  __ LoadWord8Field(map_bit_field, map_bit_field, offsetof(Map, bit_field_));
  __ TestAndBranch(map_bit_field, Map::Bits1::IsUndetectableBit::kMask, kZero,
                   &not_undetectable, Label::kNear);

  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
  __ Jump(&done, Label::kNear);

  __ Bind(&is_smi);
  __ Bind(&not_undetectable);
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
  __ Bind(&done);
}

void BaselineCompiler::VisitTestNull() {
  SelectBooleanConstant(kInterpreterAccumulatorRegister,
                        [&](Label* is_true, Label::Distance distance) {
                          __ JumpIfRoot(kInterpreterAccumulatorRegister,
                                        RootIndex::kNullValue, is_true,
                                        distance);
                        });
}

void BaselineCompiler::VisitTestUndefined() {
  SelectBooleanConstant(kInterpreterAccumulatorRegister,
                        [&](Label* is_true, Label::Distance distance) {
                          __ JumpIfRoot(kInterpreterAccumulatorRegister,
                                        RootIndex::kUndefinedValue, is_true,
                                        distance);
                        });
}

void BaselineCompiler::VisitTestTypeOf() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);

  auto literal_flag =
      static_cast<interpreter::TestTypeOfFlags::LiteralFlag>(Flag8(0));

  Label done;
  switch (literal_flag) {
    case interpreter::TestTypeOfFlags::LiteralFlag::kNumber: {
      Label is_smi, is_heap_number;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);
      __ JumpIfObjectTypeFast(kEqual, kInterpreterAccumulatorRegister,
                              HEAP_NUMBER_TYPE, &is_heap_number, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&is_heap_number);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kString: {
      Label is_smi, bad_instance_type;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);
      static_assert(INTERNALIZED_TWO_BYTE_STRING_TYPE == FIRST_TYPE);
      __ JumpIfObjectType(kGreaterThanEqual, kInterpreterAccumulatorRegister,
                          FIRST_NONSTRING_TYPE, scratch_scope.AcquireScratch(),
                          &bad_instance_type, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&bad_instance_type);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kSymbol: {
      Label is_smi, bad_instance_type;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);
      __ JumpIfObjectTypeFast(kNotEqual, kInterpreterAccumulatorRegister,
                              SYMBOL_TYPE, &bad_instance_type, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&bad_instance_type);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kBoolean: {
      Label is_true, is_false;
      __ JumpIfRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue,
                    &is_true, Label::kNear);
      __ JumpIfRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue,
                    &is_false, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_true);
      __ Bind(&is_false);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kBigInt: {
      Label is_smi, bad_instance_type;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);
      __ JumpIfObjectTypeFast(kNotEqual, kInterpreterAccumulatorRegister,
                              BIGINT_TYPE, &bad_instance_type, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&bad_instance_type);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kUndefined: {
      Label is_smi, is_null, not_undetectable;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);

      // null is undetectable, so test it explicitly, and return false.
      __ JumpIfRoot(kInterpreterAccumulatorRegister, RootIndex::kNullValue,
                    &is_null, Label::kNear);

      // All other undetectable maps are typeof undefined.
      Register map_bit_field = kInterpreterAccumulatorRegister;
      __ LoadMap(map_bit_field, kInterpreterAccumulatorRegister);
      __ LoadWord8Field(map_bit_field, map_bit_field,
                        offsetof(Map, bit_field_));
      __ TestAndBranch(map_bit_field, Map::Bits1::IsUndetectableBit::kMask,
                       kZero, &not_undetectable, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&is_null);
      __ Bind(&not_undetectable);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kFunction: {
      Label is_smi, not_callable, undetectable;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);

      // Check if the map is callable but not undetectable.
      Register map_bit_field = kInterpreterAccumulatorRegister;
      __ LoadMap(map_bit_field, kInterpreterAccumulatorRegister);
      __ LoadWord8Field(map_bit_field, map_bit_field,
                        offsetof(Map, bit_field_));
      __ TestAndBranch(map_bit_field, Map::Bits1::IsCallableBit::kMask, kZero,
                       &not_callable, Label::kNear);
      __ TestAndBranch(map_bit_field, Map::Bits1::IsUndetectableBit::kMask,
                       kNotZero, &undetectable, Label::kNear);

      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&not_callable);
      __ Bind(&undetectable);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kObject: {
      Label is_smi, is_null, bad_instance_type, undetectable_or_callable;
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);

      // If the object is null, return true.
      __ JumpIfRoot(kInterpreterAccumulatorRegister, RootIndex::kNullValue,
                    &is_null, Label::kNear);

      // If the object's instance type isn't within the range, return false.
      static_assert(LAST_JS_RECEIVER_TYPE == LAST_TYPE);
      Register map = scratch_scope.AcquireScratch();
      __ JumpIfObjectType(kLessThan, kInterpreterAccumulatorRegister,
                          FIRST_JS_RECEIVER_TYPE, map, &bad_instance_type,
                          Label::kNear);

      // If the map is undetectable or callable, return false.
      Register map_bit_field = kInterpreterAccumulatorRegister;
      __ LoadWord8Field(map_bit_field, map, offsetof(Map, bit_field_));
      __ TestAndBranch(map_bit_field,
                       Map::Bits1::IsUndetectableBit::kMask |
                           Map::Bits1::IsCallableBit::kMask,
                       kNotZero, &undetectable_or_callable, Label::kNear);

      __ Bind(&is_null);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kTrueValue);
      __ Jump(&done, Label::kNear);

      __ Bind(&is_smi);
      __ Bind(&bad_instance_type);
      __ Bind(&undetectable_or_callable);
      __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kFalseValue);
      break;
    }
    case interpreter::TestTypeOfFlags::LiteralFlag::kOther:
    default:
      UNREACHABLE();
  }
  __ Bind(&done);
}

void BaselineCompiler::VisitToName() {
  CallBuiltin<Builtin::kToName>(kInterpreterAccumulatorRegister);
}

template <Builtin kBuiltin>
void BaselineCompiler::BuildToNumberOrNumeric() {
  int feedback_offset =
      iterator().GetEmbeddedFeedbackOffset(kUnaryEmbeddedFeedbackOperandIndex);
  Label done;
  if (v8_flags.sparkplug_inline_smi) {
    BinaryOperationFeedback::Type feedback_type =
        BinaryOperationFeedback::DecodeTypeIndex(
            static_cast<BinaryOperationFeedback::TypeIndex>(
                EmbeddedFeedback(kUnaryEmbeddedFeedbackOperandIndex)));
    // ToNumber and ToNumeric return Smi and HeapNumber inputs unchanged.
    if (feedback_type == BinaryOperationFeedback::kSignedSmall ||
        feedback_type == BinaryOperationFeedback::kNumber) {
      ASM_CODE_COMMENT_STRING(&masm_, "inlined Number fast path");
      __ JumpIfSmi(kInterpreterAccumulatorRegister, &done);
      if (feedback_type == BinaryOperationFeedback::kNumber) {
        __ JumpIfObjectTypeFast(kEqual, kInterpreterAccumulatorRegister,
                                HEAP_NUMBER_TYPE, &done);
      }
    }
  }
  CallBuiltin<kBuiltin>(kInterpreterAccumulatorRegister, feedback_offset);
  __ Bind(&done);
  return;
}

void BaselineCompiler::VisitToNumber() {
  BuildToNumberOrNumeric<Builtin::kToNumber_Baseline>();
}

void BaselineCompiler::VisitToNumeric() {
  BuildToNumberOrNumeric<Builtin::kToNumeric_Baseline>();
}

void BaselineCompiler::VisitToObject() {
  SaveAccumulatorScope save_accumulator(this, &basm_);
  CallBuiltin<Builtin::kToObject>(kInterpreterAccumulatorRegister);
  StoreRegister(0, kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitToString() {
  CallBuiltin<Builtin::kToString>(kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitToBoolean() {
  CallBuiltin<Builtin::kToBoolean>(kInterpreterAccumulatorRegister);
}

void BaselineCompiler::VisitCreateRegExpLiteral() {
  CallBuiltin<Builtin::kCreateRegExpLiteral>(
      FeedbackVector(),         // feedback vector
      FeedbackSlotAsTagged(1),  // slot
      Constant<HeapObject>(0),  // pattern
      Flag16AsSmi(2));          // flags
}

void BaselineCompiler::VisitCreateArrayLiteral() {
  uint32_t flags = Flag8(2);
  int32_t flags_raw = static_cast<int32_t>(
      interpreter::CreateArrayLiteralFlags::FlagsBits::decode(flags));
  if (flags &
      interpreter::CreateArrayLiteralFlags::FastCloneSupportedBit::kMask) {
    CallBuiltin<Builtin::kCreateShallowArrayLiteral>(
        FeedbackVector(),          // feedback vector
        FeedbackSlotAsTagged(1),   // slot
        Constant<HeapObject>(0),   // constant elements
        Smi::FromInt(flags_raw));  // flags
  } else {
    CallBuiltin<Builtin::kCreateArrayFromSlowBoilerplate>(
        FeedbackVector(),          // feedback vector
        FeedbackSlotAsTagged(1),   // slot
        Constant<HeapObject>(0),   // constant elements
        Smi::FromInt(flags_raw));  // flags
  }
}

void BaselineCompiler::VisitCreateArrayFromIterable() {
  CallBuiltin<Builtin::kIterableToListWithSymbolLookup>(
      kInterpreterAccumulatorRegister);  // iterable
}

void BaselineCompiler::VisitCreateEmptyArrayLiteral() {
  CallBuiltin<Builtin::kCreateEmptyArrayLiteral>(FeedbackVector(),
                                                 FeedbackSlotAsTagged(0));
}

void BaselineCompiler::VisitCreateObjectLiteral() {
  uint32_t flags = Flag8(2);
  int32_t flags_raw = static_cast<int32_t>(
      interpreter::CreateObjectLiteralFlags::FlagsBits::decode(flags));
  if (flags &
      interpreter::CreateObjectLiteralFlags::FastCloneSupportedBit::kMask) {
    CallBuiltin<Builtin::kCreateShallowObjectLiteral>(
        FeedbackVector(),                           // feedback vector
        FeedbackSlotAsTagged(1),                    // slot
        Constant<ObjectBoilerplateDescription>(0),  // boilerplate
        Smi::FromInt(flags_raw));                   // flags
  } else {
    CallBuiltin<Builtin::kCreateObjectFromSlowBoilerplate>(
        FeedbackVector(),                           // feedback vector
        FeedbackSlotAsTagged(1),                    // slot
        Constant<ObjectBoilerplateDescription>(0),  // boilerplate
        Smi::FromInt(flags_raw));                   // flags
  }
}

void BaselineCompiler::VisitCreateEmptyObjectLiteral() {
  CallBuiltin<Builtin::kCreateEmptyLiteralObject>();
}

void BaselineCompiler::VisitCloneObject() {
  uint32_t flags = Flag8(1);
  int32_t raw_flags =
      interpreter::CreateObjectLiteralFlags::FlagsBits::decode(flags);
  CallBuiltin<Builtin::kCloneObjectICBaseline>(
      RegisterOperand(0),        // source
      Smi::FromInt(raw_flags),   // flags
      FeedbackSlotAsTagged(2));  // slot
}

void BaselineCompiler::VisitGetTemplateObject() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  CallBuiltin<Builtin::kGetTemplateObject>(
      shared_function_info_,    // shared function info
      Constant<HeapObject>(0),  // description
      FeedbackSlot(1),          // slot
      FeedbackVector());        // feedback_vector
}

void BaselineCompiler::VisitCreateClosure() {
  Register feedback_cell =
      FastNewClosureBaselineDescriptor::GetRegisterParameter(
          FastNewClosureBaselineDescriptor::kFeedbackCell);
  LoadClosureFeedbackArray(feedback_cell);
  __ LoadFixedArrayElement(feedback_cell, feedback_cell, FeedbackSlot(1));

  uint32_t flags = Flag8(2);
  if (interpreter::CreateClosureFlags::FastNewClosureBit::decode(flags)) {
    CallBuiltin<Builtin::kFastNewClosureBaseline>(
        Constant<SharedFunctionInfo>(0), feedback_cell);
  } else {
    CallRuntime(Runtime::kNewClosure, Constant<SharedFunctionInfo>(0),
                feedback_cell);
  }
}

void BaselineCompiler::VisitCreateBlockContext() {
  CallRuntime(Runtime::kPushBlockContext, Constant<ScopeInfo>(0));
}

void BaselineCompiler::VisitCreateCatchContext() {
  CallRuntime(Runtime::kPushCatchContext,
              RegisterOperand(0),  // exception
              Constant<ScopeInfo>(1));
}

void BaselineCompiler::VisitCreateFunctionContext() {
  Handle<ScopeInfo> info = Constant<ScopeInfo>(0);
  uint32_t slot_count = Uint(1);
  DCHECK_LE(slot_count, ConstructorBuiltins::MaximumFunctionContextSlots());
  DCHECK_EQ(info->scope_type(), ScopeType::FUNCTION_SCOPE);
  CallBuiltin<Builtin::kFastNewFunctionContextFunction>(info, slot_count);
}

void BaselineCompiler::VisitCreateFunctionContextWithCells() {
  Handle<ScopeInfo> info = Constant<ScopeInfo>(0);
  uint32_t slot_count = Uint(1);
  DCHECK_LE(slot_count, ConstructorBuiltins::MaximumFunctionContextSlots());
  DCHECK_EQ(info->scope_type(), ScopeType::FUNCTION_SCOPE);
  CallBuiltin<Builtin::kFastNewFunctionContextFunctionWithCells>(info,
                                                                 slot_count);
}

void BaselineCompiler::VisitCreateEvalContext() {
  Handle<ScopeInfo> info = Constant<ScopeInfo>(0);
  uint32_t slot_count = Uint(1);
  if (slot_count < static_cast<uint32_t>(
                       ConstructorBuiltins::MaximumFunctionContextSlots())) {
    DCHECK_EQ(info->scope_type(), ScopeType::EVAL_SCOPE);
    CallBuiltin<Builtin::kFastNewFunctionContextEval>(info, slot_count);
  } else {
    CallRuntime(Runtime::kNewFunctionContext, Constant<ScopeInfo>(0));
  }
}

void BaselineCompiler::VisitCreateWithContext() {
  CallRuntime(Runtime::kPushWithContext,
              RegisterOperand(0),  // object
              Constant<ScopeInfo>(1));
}

void BaselineCompiler::VisitCreateMappedArguments() {
  if (shared_function_info_->has_duplicate_parameters()) {
    CallRuntime(Runtime::kNewSloppyArguments, __ FunctionOperand());
  } else {
    CallBuiltin<Builtin::kFastNewSloppyArguments>(__ FunctionOperand());
  }
}

void BaselineCompiler::VisitCreateUnmappedArguments() {
  CallBuiltin<Builtin::kFastNewStrictArguments>(__ FunctionOperand());
}

void BaselineCompiler::VisitCreateRestParameter() {
  CallBuiltin<Builtin::kFastNewRestArguments>(__ FunctionOperand());
}

void BaselineCompiler::VisitJumpLoop() {
#ifndef V8_JITLESS
  Label osr_armed, osr_not_armed;
  using D = OnStackReplacementDescriptor;
  Register feedback_vector = Register::no_reg();
  Register osr_state = Register::no_reg();
  const int loop_depth = iterator().GetImmediateOperand(1);
  {
    ASM_CODE_COMMENT_STRING(&masm_, "OSR Check Armed");
    BaselineAssembler::ScratchRegisterScope temps(&basm_);
    feedback_vector = temps.AcquireScratch();
    osr_state = temps.AcquireScratch();
    LoadFeedbackVector(feedback_vector);
    __ LoadWord8Field(osr_state, feedback_vector,
                      offsetof(::v8::internal::FeedbackVector, osr_state_));
    static_assert(FeedbackVector::OsrState::MaybeHasMaglevOsrCodeBit::encode(
                      true) > FeedbackVector::kMaxOsrUrgency);
    static_assert(FeedbackVector::OsrState::MaybeHasTurbofanOsrCodeBit::encode(
                      true) > FeedbackVector::kMaxOsrUrgency);
    __ JumpIfByte(kUnsignedGreaterThan, osr_state, loop_depth, &osr_armed,
                  Label::kNear);
  }

  __ Bind(&osr_not_armed);
#endif  // !V8_JITLESS
  Label* label = &labels_[iterator().GetJumpTargetOffset()];
  int weight = iterator().GetRelativeJumpTargetOffset() -
               iterator().current_bytecode_size_without_prefix();
  // We can pass in the same label twice since it's a back edge and thus already
  // bound.
  DCHECK(label->is_bound());
  UpdateInterruptBudgetAndJumpToLabel(weight, label, label, kEnableStackCheck);

#ifndef V8_JITLESS
  {
    // In case we deopt during the above interrupt check then this part of the
    // jump loop is skipped. This is not a problem as nothing observable happens
    // here.
#ifdef DEBUG
    effect_state_.safe_to_skip = true;
#endif

    ASM_CODE_COMMENT_STRING(&masm_, "OSR Handle Armed");
    __ Bind(&osr_armed);
    Register maybe_target_code = D::MaybeTargetCodeRegister();
    Label osr;
    {
      BaselineAssembler::ScratchRegisterScope temps(&basm_);
      Register scratch0 = temps.AcquireScratch();
      Register scratch1 = temps.AcquireScratch();
      DCHECK_EQ(scratch0, feedback_vector);
      DCHECK_EQ(scratch1, osr_state);
      DCHECK(!AreAliased(maybe_target_code, scratch0, scratch1));
      __ TryLoadOptimizedOsrCode(maybe_target_code, scratch0,
                                 iterator().GetSlotOperand(2), &osr,
                                 Label::kNear);
      __ DecodeField<FeedbackVector::OsrState::OsrUrgencyBits>(scratch1);
      __ JumpIfByte(kUnsignedLessThanEqual, scratch1, loop_depth,
                    &osr_not_armed, Label::kNear);
    }

    __ Bind(&osr);
    Label do_osr;
    weight =
        base::ClampMul(bytecode_->length(), v8_flags.osr_to_tierup.value());
    __ Push(maybe_target_code);
    UpdateInterruptBudgetAndJumpToLabel(-weight, nullptr, &do_osr,
                                        kDisableStackCheck);
    __ Bind(&do_osr);
    Register expected_osr_offset = D::ExpectedOsrOffsetRegister();
    __ Move(expected_osr_offset, Smi::FromInt(iterator().current_offset()));
    __ Pop(maybe_target_code);
    CallBuiltin<Builtin::kBaselineOnStackReplacement>(maybe_target_code,
                                                      expected_osr_offset);
    __ AddToInterruptBudgetAndJumpIfNotExceeded(weight, nullptr);
    __ Jump(&osr_not_armed, Label::kNear);

#ifdef DEBUG
    effect_state_.safe_to_skip = false;
#endif
  }
#endif  // !V8_JITLESS
}

void BaselineCompiler::VisitJump() { __ Jump(BuildForwardJumpLabel()); }

void BaselineCompiler::VisitJumpConstant() { VisitJump(); }

void BaselineCompiler::VisitJumpIfNullConstant() { VisitJumpIfNull(); }

void BaselineCompiler::VisitJumpIfNotNullConstant() { VisitJumpIfNotNull(); }

void BaselineCompiler::VisitJumpIfUndefinedConstant() {
  VisitJumpIfUndefined();
}

void BaselineCompiler::VisitJumpIfNotUndefinedConstant() {
  VisitJumpIfNotUndefined();
}

void BaselineCompiler::VisitJumpIfUndefinedOrNullConstant() {
  VisitJumpIfUndefinedOrNull();
}

void BaselineCompiler::VisitJumpIfTrueConstant() { VisitJumpIfTrue(); }

void BaselineCompiler::VisitJumpIfFalseConstant() { VisitJumpIfFalse(); }

void BaselineCompiler::VisitJumpIfJSReceiverConstant() {
  VisitJumpIfJSReceiver();
}

void BaselineCompiler::VisitJumpIfForInDoneConstant() {
  VisitJumpIfForInDone();
}

void BaselineCompiler::VisitJumpIfToBooleanTrueConstant() {
  VisitJumpIfToBooleanTrue();
}

void BaselineCompiler::VisitJumpIfToBooleanFalseConstant() {
  VisitJumpIfToBooleanFalse();
}

void BaselineCompiler::VisitJumpIfToBooleanTrue() {
  Label dont_jump;
  JumpIfToBoolean(false, &dont_jump, Label::kNear);
  __ Jump(BuildForwardJumpLabel());
  __ Bind(&dont_jump);
}

void BaselineCompiler::VisitJumpIfToBooleanFalse() {
  Label dont_jump;
  JumpIfToBoolean(true, &dont_jump, Label::kNear);
  __ Jump(BuildForwardJumpLabel());
  __ Bind(&dont_jump);
}

void BaselineCompiler::VisitJumpIfTrue() { JumpIfRoot(RootIndex::kTrueValue); }

void BaselineCompiler::VisitJumpIfFalse() {
  JumpIfRoot(RootIndex::kFalseValue);
}

void BaselineCompiler::VisitJumpIfNull() { JumpIfRoot(RootIndex::kNullValue); }

void BaselineCompiler::VisitJumpIfNotNull() {
  JumpIfNotRoot(RootIndex::kNullValue);
}

void BaselineCompiler::VisitJumpIfUndefined() {
  JumpIfRoot(RootIndex::kUndefinedValue);
}

void BaselineCompiler::VisitJumpIfNotUndefined() {
  JumpIfNotRoot(RootIndex::kUndefinedValue);
}

void BaselineCompiler::VisitJumpIfUndefinedOrNull() {
  Label do_jump, dont_jump;
  __ JumpIfRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue,
                &do_jump);
  __ JumpIfNotRoot(kInterpreterAccumulatorRegister, RootIndex::kNullValue,
                   &dont_jump, Label::kNear);
  __ Bind(&do_jump);
  __ Jump(BuildForwardJumpLabel());
  __ Bind(&dont_jump);
}

void BaselineCompiler::VisitJumpIfJSReceiver() {
  Label is_smi, dont_jump;
  __ JumpIfSmi(kInterpreterAccumulatorRegister, &is_smi, Label::kNear);

#if V8_STATIC_ROOTS_BOOL
  __ JumpIfJSAnyIsPrimitive(kInterpreterAccumulatorRegister, &dont_jump,
                            Label::Distance::kNear);
#else
  __ JumpIfObjectTypeFast(kLessThan, kInterpreterAccumulatorRegister,
                          FIRST_JS_RECEIVER_TYPE, &dont_jump);
#endif
  __ Jump(BuildForwardJumpLabel());

  __ Bind(&is_smi);
  __ Bind(&dont_jump);
}

void BaselineCompiler::VisitJumpIfForInDone() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register index = scratch_scope.AcquireScratch();
  LoadRegister(index, 1);
  __ JumpIfTagged(kEqual, index, __ RegisterFrameOperand(RegisterOperand(2)),
                  BuildForwardJumpLabel());
}

void BaselineCompiler::VisitSwitchOnSmiNoFeedback() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  interpreter::JumpTableTargetOffsets offsets =
      iterator().GetJumpTableTargetOffsets();

  if (offsets.size() == 0) return;

  int case_value_base = (*offsets.begin()).case_value;

  std::unique_ptr<Label*[]> labels = std::make_unique<Label*[]>(offsets.size());
  for (interpreter::JumpTableTargetOffset offset : offsets) {
    labels[offset.case_value - case_value_base] =
        EnsureLabel(offset.target_offset);
  }
  Register case_value = scratch_scope.AcquireScratch();
  __ SmiUntag(case_value, kInterpreterAccumulatorRegister);
  __ Switch(case_value, case_value_base, labels.get(), offsets.size());
}

void BaselineCompiler::VisitForInEnumerate() {
  CallBuiltin<Builtin::kForInEnumerate>(RegisterOperand(0));
}

void BaselineCompiler::VisitForInPrepare() {
  StoreRegister(0, kInterpreterAccumulatorRegister);
  CallBuiltin<Builtin::kForInPrepare>(kInterpreterAccumulatorRegister,
                                      FeedbackSlotAsTagged(1),
                                      FeedbackVector());
  interpreter::Register first = iterator().GetRegisterOperand(0);
  interpreter::Register second(first.index() + 1);
  interpreter::Register third(first.index() + 2);
  __ StoreRegister(second, kReturnRegister0);
  __ StoreRegister(third, kReturnRegister1);
}

void BaselineCompiler::VisitForInNext() {
  interpreter::Register cache_type, cache_array;
  std::tie(cache_type, cache_array) = iterator().GetRegisterPairOperand(2);
  CallBuiltin<Builtin::kForInNext>(FeedbackSlot(3),     // vector slot
                                   RegisterOperand(0),  // object
                                   cache_array,         // cache array
                                   cache_type,          // cache type
                                   RegisterOperand(1),  // index
                                   FeedbackVector());   // feedback vector
}

void BaselineCompiler::VisitForInStep() {
  // In-place RMW bypasses the cache-aware write path.
  __ IncrementSmi(__ RegisterFrameOperand(RegisterOperand(0)));
  __ InvalidateRegCache();
}

void BaselineCompiler::VisitSetPendingMessage() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register pending_message = scratch_scope.AcquireScratch();
  __ Move(pending_message,
          ExternalReference::address_of_pending_message(local_isolate_));
  Register tmp = scratch_scope.AcquireScratch();
  __ Move(tmp, kInterpreterAccumulatorRegister);
  __ Move(kInterpreterAccumulatorRegister, MemOperand(pending_message, 0));
  __ Move(MemOperand(pending_message, 0), tmp);
}

void BaselineCompiler::VisitThrow() {
  CallRuntime(Runtime::kThrow, kInterpreterAccumulatorRegister);
  __ Trap();
}

void BaselineCompiler::VisitReThrow() {
  CallRuntime(Runtime::kReThrow, kInterpreterAccumulatorRegister);
  __ Trap();
}

void BaselineCompiler::VisitReturn() {
  ASM_CODE_COMMENT_STRING(&masm_, "Return");
  int parameter_count = bytecode_->parameter_count();

  TailCallBuiltin<Builtin::kBaselineLeaveFrame>(parameter_count);
}

void BaselineCompiler::VisitThrowReferenceErrorIfTdzHole() {
  Label done;
  __ JumpIfNotRoot(kInterpreterAccumulatorRegister, RootIndex::kTdzHoleValue,
                   &done);
  CallRuntime(Runtime::kThrowAccessedUninitializedVariable, Constant<Name>(0));
  // Unreachable.
  __ Trap();
  __ Bind(&done);
}

void BaselineCompiler::VisitThrowSuperNotCalledIfTdzHole() {
  Label done;
  __ JumpIfNotRoot(kInterpreterAccumulatorRegister, RootIndex::kTdzHoleValue,
                   &done);
  CallRuntime(Runtime::kThrowSuperNotCalled);
  // Unreachable.
  __ Trap();
  __ Bind(&done);
}

void BaselineCompiler::VisitThrowSuperAlreadyCalledIfNotTdzHole() {
  Label done;
  __ JumpIfRoot(kInterpreterAccumulatorRegister, RootIndex::kTdzHoleValue,
                &done);
  CallRuntime(Runtime::kThrowSuperAlreadyCalledError);
  // Unreachable.
  __ Trap();
  __ Bind(&done);
}

void BaselineCompiler::VisitThrowIfNotSuperConstructor() {
  Label done;

  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register reg = scratch_scope.AcquireScratch();
  LoadRegister(reg, 0);
  Register map_bit_field = scratch_scope.AcquireScratch();
  __ LoadMap(map_bit_field, reg);
  __ LoadWord8Field(map_bit_field, map_bit_field, offsetof(Map, bit_field_));
  __ TestAndBranch(map_bit_field, Map::Bits1::IsConstructorBit::kMask, kNotZero,
                   &done, Label::kNear);

  CallRuntime(Runtime::kThrowNotSuperConstructor, reg, __ FunctionOperand());

  __ Bind(&done);
}

void BaselineCompiler::VisitSwitchOnGeneratorState() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);

  Label fallthrough;

  Register generator_object = scratch_scope.AcquireScratch();
  LoadRegister(generator_object, 0);
  __ JumpIfRoot(generator_object, RootIndex::kUndefinedValue, &fallthrough);

  Register continuation = scratch_scope.AcquireScratch();
  __ LoadTaggedSignedFieldAndUntag(continuation, generator_object,
                                   offsetof(JSGeneratorObject, continuation_));
  __ StoreTaggedSignedField(
      generator_object, offsetof(JSGeneratorObject, continuation_),
      Smi::FromInt(JSGeneratorObject::kGeneratorExecuting));

  Register context = scratch_scope.AcquireScratch();
  __ LoadTaggedField(context, generator_object,
                     offsetof(JSGeneratorObject, context_));
  __ StoreContext(context);

  interpreter::JumpTableTargetOffsets offsets =
      iterator().GetJumpTableTargetOffsets();

  if (0 < offsets.size()) {
    DCHECK_EQ(0, (*offsets.begin()).case_value);

    std::unique_ptr<Label*[]> labels =
        std::make_unique<Label*[]>(offsets.size());
    for (interpreter::JumpTableTargetOffset offset : offsets) {
      labels[offset.case_value] = EnsureLabel(offset.target_offset);
    }
    __ Switch(continuation, 0, labels.get(), offsets.size());
    // We should never fall through this switch.
    // TODO(v8:11429,leszeks): Maybe remove the fallthrough check in the Switch?
    __ Trap();
  }

  __ Bind(&fallthrough);
}

void BaselineCompiler::VisitSuspendGenerator() {
  DCHECK_EQ(iterator().GetRegisterOperand(1), interpreter::Register(0));
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register generator_object = scratch_scope.AcquireScratch();
  LoadRegister(generator_object, 0);
  {
    SaveAccumulatorScope accumulator_scope(this, &basm_);

    CallBuiltin<Builtin::kSuspendGeneratorBaseline>(
        generator_object,
        static_cast<int>(Uint(3)),            // suspend_id
        static_cast<int>(RegisterCount(2)));  // register_count
  }
  int parameter_count = bytecode_->parameter_count();

  TailCallBuiltin<Builtin::kBaselineLeaveFrame>(parameter_count);
}

void BaselineCompiler::VisitResumeGenerator() {
  DCHECK_EQ(iterator().GetRegisterOperand(1), interpreter::Register(0));
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register generator_object = scratch_scope.AcquireScratch();
  LoadRegister(generator_object, 0);
  CallBuiltin<Builtin::kResumeGeneratorBaseline>(
      generator_object,
      static_cast<int>(RegisterCount(2)));  // register_count
}

void BaselineCompiler::VisitForOfNext() {
  BaselineAssembler::ScratchRegisterScope scratch_scope(&basm_);
  Register object = scratch_scope.AcquireScratch();
  Register next = scratch_scope.AcquireScratch();
  __ LoadRegister(object, RegisterOperand(0));
  __ LoadRegister(next, RegisterOperand(1));

  CallBuiltin<Builtin::kForOfNextBaseline>(object,                 // object
                                           next,                   // next
                                           FeedbackSlotAsSmi(2));  // call_slot
}

void BaselineCompiler::VisitGetIterator() {
  CallBuiltin<Builtin::kGetIteratorBaseline>(
      RegisterOperand(0),        // receiver
      FeedbackSlotAsTagged(1),   // load_slot
      FeedbackSlotAsTagged(2));  // call_slot
}

void BaselineCompiler::VisitArrayDestructure() {
  interpreter::Register first_reg = RegisterOperand(0);
  uint32_t count = RegisterCount(1);
  Register first_reg_addr = ArrayDestructureDescriptor::GetRegisterParameter(2);
  __ RegisterFrameAddress(first_reg, first_reg_addr);
  CallBuiltin<Builtin::kArrayDestructure>(
      kInterpreterAccumulatorRegister, static_cast<int>(count), first_reg_addr);
}

void BaselineCompiler::VisitDebugger() {
  CallRuntime(Runtime::kHandleDebuggerStatement);
}

void BaselineCompiler::VisitIncBlockCounter() {
  SaveAccumulatorScope accumulator_scope(this, &basm_);
  CallBuiltin<Builtin::kIncBlockCounter>(
      __ FunctionOperand(), CoverageSlotAsSmi(0));  // coverage array slot
}

void BaselineCompiler::VisitAbort() {
  CallRuntime(Runtime::kAbort, AbortReasonAsSmi(0));
  __ Trap();
}

void BaselineCompiler::VisitWide() {
  // Consumed by the BytecodeArrayIterator.
  UNREACHABLE();
}

void BaselineCompiler::VisitExtraWide() {
  // Consumed by the BytecodeArrayIterator.
  UNREACHABLE();
}

void BaselineCompiler::VisitIllegal() {
  // Not emitted in valid bytecode.
  UNREACHABLE();
}
#define DEBUG_BREAK(Name, ...) \
  void BaselineCompiler::Visit##Name() { UNREACHABLE(); }
DEBUG_BREAK_BYTECODE_LIST(DEBUG_BREAK)
#undef DEBUG_BREAK

SaveAccumulatorScope::SaveAccumulatorScope(BaselineCompiler* compiler,
                                           BaselineAssembler* assembler)
    :
#ifdef DEBUG
      compiler_(compiler),
#endif
      assembler_(assembler) {
#ifdef DEBUG
  DCHECK(!compiler_->effect_state_.accumulator_on_stack);
  compiler_->effect_state_.accumulator_on_stack = true;
#endif  // DEBUG
  ASM_CODE_COMMENT(assembler_->masm());
  assembler_->Push(kInterpreterAccumulatorRegister);
}

SaveAccumulatorScope::~SaveAccumulatorScope() {
#ifdef DEBUG
  DCHECK(compiler_->effect_state_.accumulator_on_stack);
  compiler_->effect_state_.accumulator_on_stack = false;
#endif  // DEBUG
  ASM_CODE_COMMENT(assembler_->masm());
  assembler_->Pop(kInterpreterAccumulatorRegister);
}

#undef RCS_BASELINE_SCOPE
#undef __

}  // namespace baseline
}  // namespace internal
}  // namespace v8
