// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_BASELINE_BASELINE_COMPILER_H_
#define V8_BASELINE_BASELINE_COMPILER_H_

#include <cstdint>
#include <optional>
#include <vector>

#include "src/base/logging.h"
#include "src/base/numerics/checked_math.h"
#include "src/base/pointer-with-payload.h"
#include "src/base/threaded-list.h"
#include "src/base/vlq.h"
#include "src/baseline/baseline-assembler.h"
#include "src/common/operation.h"
#include "src/execution/local-isolate.h"
#include "src/handles/handles.h"
#include "src/interpreter/bytecode-array-iterator.h"
#include "src/interpreter/bytecode-register.h"
#include "src/interpreter/interpreter-intrinsics.h"
#include "src/logging/counters.h"
#include "src/objects/map.h"
#include "src/objects/tagged-index.h"
#include "src/utils/bit-vector.h"
#include "src/zone/zone-containers.h"

namespace v8 {
namespace internal {

class BytecodeArray;

namespace baseline {

// BaselineCompiler::label_tags_ layout: two bits per bytecode offset, one for
// "has a label" (a jump target) and one for "is an indirect jump target".
constexpr int kLabelTagsPerOffset = 2;
constexpr int JumpTargetTag(int offset) { return offset * kLabelTagsPerOffset; }
constexpr int IndirectJumpTargetTag(int offset) {
  return offset * kLabelTagsPerOffset + 1;
}
inline bool IsAnyJumpTarget(const BitVector& label_tags, int offset) {
  return label_tags.Contains(JumpTargetTag(offset)) ||
         label_tags.Contains(IndirectJumpTargetTag(offset));
}

#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
// At bytecode `offset`, pool entry `pool_index` starts caching `reg`.
struct RegCacheSlotRemap {
  uint32_t offset;
  uint8_t pool_index;
  interpreter::Register reg;
};
// Sorted by offset.
using RegCacheSlotRemaps = SmallZoneVector<RegCacheSlotRemap, 16>;

// Compile-time analysis that picks which bytecode registers the cache holds.
// Exposed for unit tests.
namespace reg_cache {

// Maps register indices (parameters are negative) onto a dense [0, size).
class V8_EXPORT_PRIVATE RegisterIndexSpace {
 public:
  explicit RegisterIndexSpace(Handle<BytecodeArray> bytecode);
  RegisterIndexSpace(int lo, int hi) : lo_(lo), hi_(hi) {}

  int size() const { return hi_ - lo_; }
  // `reg_index` must lie in the frame.
  int Dense(int reg_index) const {
    DCHECK(reg_index >= lo_ && reg_index < hi_);
    return reg_index - lo_;
  }
  int Sparse(int dense) const { return dense + lo_; }

 private:
  int lo_;
  int hi_;
};

// Collects one window's copies via Open/Hit/Settle; EndWindow() assigns them
// to pool entries and emits RegCacheSlotRemaps.
class V8_EXPORT_PRIVATE WindowAllocator {
 public:
  WindowAllocator(const RegisterIndexSpace& space, int pool_size,
                  RegCacheSlotRemaps* remaps, Zone* zone);

  bool IsOpen(int reg_index) const {
    return open_[space_.Dense(reg_index)].hits >= 0;
  }
  // Starts a copy of `reg_index` at a store.
  void Open(int reg_index, int offset, int bc_index);
  // Counts a read of an open copy.
  void Hit(int reg_index, int bc_index);
  // Ends the open copy's live range, e.g. on overwrite.
  void Settle(int reg_index);
  // Call once per window, including the last one.
  void EndWindow() {
    // Most windows have nothing to allocate.
    if (open_regs_.empty() && live_ranges_.empty()) return;
    FlushWindow();
  }

 private:
  // hits < 0 means no copy is open.
  struct OpenEvent {
    int hits;
    int open_offset;
    int open_bc_index;
    int last_hit_bc_index;
    // Index into open_regs_ while open.
    int open_regs_pos;
  };
  struct LiveRange {
    int open_bc;
    int last_hit_bc;
    uint32_t open_offset;
    int reg_index;
  };

  void FlushWindow();
  void RecordLiveRange(const OpenEvent& ev, int reg_index);
  void Allocate();

  const RegisterIndexSpace& space_;
  const int pool_size_;
  RegCacheSlotRemaps* const remaps_;
  ZoneVector<OpenEvent> open_;
  SmallZoneVector<int, 16> open_regs_;
  SmallZoneVector<LiveRange, 16> live_ranges_;
};

// Cuts the bytecode into windows and records the copies worth caching.
// Every jump, switch and handler target must be tagged in `label_tags`
// (see IsAnyJumpTarget). Walks `it` to the end; the caller resets it.
V8_EXPORT_PRIVATE void ScanRegCacheWindows(
    Handle<BytecodeArray> bytecode, interpreter::BytecodeArrayIterator& it,
    int pool_size, const BitVector& label_tags, RegCacheSlotRemaps* remaps,
    Zone* zone);

}  // namespace reg_cache
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE

class BytecodeOffsetTableBuilder {
 public:
  void AddPosition(size_t pc_offset) {
    size_t pc_diff = pc_offset - previous_pc_;
    DCHECK_GE(pc_diff, 0);
    DCHECK_LE(pc_diff, std::numeric_limits<uint32_t>::max());
    base::VLQEncodeUnsigned(&bytes_, static_cast<uint32_t>(pc_diff));
    previous_pc_ = pc_offset;
  }

  template <typename IsolateT>
  Handle<TrustedByteArray> ToBytecodeOffsetTable(IsolateT* isolate);

  void Reserve(size_t size) { bytes_.reserve(size); }

 private:
  size_t previous_pc_ = 0;
  std::vector<uint8_t> bytes_;
};

class BaselineCompiler {
 public:
  explicit BaselineCompiler(LocalIsolate* local_isolate,
                            Handle<SharedFunctionInfo> shared_function_info,
                            Handle<BytecodeArray> bytecode);

  void GenerateCode();
  MaybeHandle<Code> Build();
  static base::CheckedNumeric<int> EstimateInstructionSize(
      Tagged<BytecodeArray> bytecode);

 private:
  void Prologue();
  void PrologueFillFrame();
  void PrologueHandleOptimizationState(Register feedback_vector);

  void PreVisitSingleBytecode();
  void VisitSingleBytecode();

  void VerifyFrame();
  void VerifyFrameSize();

  // Register operands.
  interpreter::Register RegisterOperand(int operand_index);
  void LoadRegister(Register output, int operand_index);
  void StoreRegister(int operand_index, Register value);
  void StoreRegisterPair(int operand_index, Register val0, Register val1);

  // Constant pool operands.
  template <typename Type>
  Handle<Type> Constant(int operand_index);
  Tagged<Smi> ConstantSmi(int operand_index);
  template <typename Type>
  void LoadConstant(Register output, int operand_index);

  // Immediate value operands.
  uint32_t Uint(int operand_index);
  int32_t Int(int operand_index);
  uint32_t ConstantPoolIndex(int operand_index);
  uint32_t FeedbackSlot(int operand_index);
  uint32_t ContextSlot(int operand_index);
  uint32_t CoverageSlot(int operand_index);
  uint32_t Flag8(int operand_index);
  uint32_t Flag16(int operand_index);
  uint8_t EmbeddedFeedback(int operand_index);
  uint32_t RegisterCount(int operand_index);
  Tagged<TaggedIndex> ConstantPoolIndexAsTagged(int operand_index);
  Tagged<TaggedIndex> FeedbackSlotAsTagged(int operand_index);
  Tagged<TaggedIndex> ContextSlotAsTagged(int operand_index);
  Tagged<TaggedIndex> CoverageSlotAsTagged(int operand_index);
  Tagged<TaggedIndex> UintAsTagged(int operand_index);
  Tagged<Smi> ConstantPoolIndexAsSmi(int operand_index);
  Tagged<Smi> FeedbackSlotAsSmi(int operand_index);
  Tagged<Smi> ContextSlotAsSmi(int operand_index);
  Tagged<Smi> CoverageSlotAsSmi(int operand_index);
  Tagged<Smi> AbortReasonAsSmi(int operand_index);
  Tagged<Smi> IntAsSmi(int operand_index);
  Tagged<Smi> UintAsSmi(int operand_index);
  Tagged<Smi> Flag8AsSmi(int operand_index);
  Tagged<Smi> Flag16AsSmi(int operand_index);

  // Jump helpers.
  Label* NewLabel();
  Label* BuildForwardJumpLabel();
  enum StackCheckBehavior {
    kEnableStackCheck,
    kDisableStackCheck,
  };
  void UpdateInterruptBudgetAndJumpToLabel(
      int weight, Label* label, Label* skip_interrupt_label,
      StackCheckBehavior stack_check_behavior);
  void JumpIfRoot(RootIndex root);
  void JumpIfNotRoot(RootIndex root);

  // Feedback vector.
  MemOperand FeedbackVector();
  void LoadFeedbackVector(Register output);
  void LoadClosureFeedbackArray(Register output);

  // Position mapping.
  void AddPosition();

  // Misc. helpers.

  // Select the root boolean constant based on the jump in the given
  // `jump_func` -- the function should jump to the given label if we want to
  // select "true", otherwise it should fall through.
  void SelectBooleanConstant(
      Register output, std::function<void(Label*, Label::Distance)> jump_func);

#ifdef V8_ENABLE_SPARKPLUG_PLUS
  // Emits an inlined Smi compare for |kOperation|, followed by a slow-path
  // call to |kSmiBuiltin|. Returns false without emitting anything when
  // inlining is disabled or when the compile-time embedded feedback hint is not
  // exactly kSignedSmall.
  template <Operation kOperation, Builtin kSmiBuiltin, Builtin kGenericBuiltin>
  bool TryEmitInlineSmiCompare(CompareOperationFeedback::Type feedback_type,
                               int feedback_index_offset);

  // Emits an inlined Smi Inc/Dec for |kOperation|, followed by a slow-path
  // call to |kSmiBuiltin|. Returns false without emitting anything when
  // inlining is disabled or when the compile-time embedded feedback hint is not
  // exactly kSignedSmall.
  template <Operation kOperation, Builtin kSmiBuiltin, Builtin kGenericBuiltin>
  bool TryEmitInlineSmiUnary(BinaryOperationFeedback::Type feedback_type,
                             int feedback_index_offset);

  struct CompareBranchCandidate {
    int true_offset;
    int false_offset;
  };

  std::optional<CompareBranchCandidate> GetCompareBranchCandidate();

  // Emits an inlined Smi Add/Sub/And/Or/Xor/ShiftRight followed by a slow-path
  // call to |kSmiBuiltin|.
  template <Operation kOperation, Builtin kSmiBuiltin, Builtin kGenericBuiltin>
  bool TryEmitInlineSmiBinaryOperation(
      BinaryOperationFeedback::Type feedback_type, int feedback_index_offset,
      Register lhs, Tagged<Smi> rhs);
#endif  // V8_ENABLE_SPARKPLUG_PLUS

  // Jumps based on calling ToBoolean on kInterpreterAccumulatorRegister.
  void JumpIfToBoolean(bool do_jump_if_true, Label* label,
                       Label::Distance distance = Label::kFar);

  // Call helpers.
  template <Builtin kBuiltin, typename... Args>
  void CallBuiltin(Args... args);
  template <typename... Args>
  void CallRuntime(Runtime::FunctionId function, Args... args);

  template <Builtin kBuiltin, typename... Args>
  void TailCallBuiltin(Args... args);

  template <ConvertReceiverMode kMode, typename... Args>
  void BuildCall(uint32_t slot, uint32_t arg_count, Args... args);

  template <Builtin kGenericBuiltin, typename LhsArg, typename RhsArg>
  void BuildExponentiate(LhsArg lhs, RhsArg rhs);

  template <Builtin kBuiltin>
  void BuildToNumberOrNumeric();

#ifdef V8_TRACE_UNOPTIMIZED
  void TraceBytecode(Runtime::FunctionId function_id);
#endif

#if defined(V8_TRACE_UNOPTIMIZED) || defined(V8_DUMPLING)
  void EmitTraceBytecodeRuntimeCall(Runtime::FunctionId function_id);
#endif

  // Single bytecode visitors.
#define DECLARE_VISITOR(name, ...) void Visit##name();
  BYTECODE_LIST(DECLARE_VISITOR, DECLARE_VISITOR)
#undef DECLARE_VISITOR

  // Intrinsic call visitors.
#define DECLARE_VISITOR(name, ...) \
  void VisitIntrinsic##name(interpreter::RegisterList args);
  INTRINSICS_LIST(DECLARE_VISITOR)
#undef DECLARE_VISITOR

  const interpreter::BytecodeArrayIterator& iterator() { return iterator_; }

  LocalIsolate* local_isolate_;
  RuntimeCallStats* stats_;
  Handle<SharedFunctionInfo> shared_function_info_;
  Handle<HeapObject> interpreter_data_;
  Handle<BytecodeArray> bytecode_;
  Zone zone_;
  MacroAssembler masm_;
  BaselineAssembler basm_;
  interpreter::BytecodeArrayIterator iterator_;
  BytecodeOffsetTableBuilder bytecode_offset_table_builder_;
  bool allow_sparkplug_plus_;

  // Mark location as a jump target reachable via indirect branches, required
  // for CFI.
  using MarkAsIndirectJumpTarget =
      base::StrongAlias<struct MarkAsIndirectJumpTargetTag, bool>;

  Label* EnsureLabel(int offset,
                     MarkAsIndirectJumpTarget mark = MarkAsIndirectJumpTarget{
                         false}) {
    Label* label = &labels_[offset];
    if (!label_tags_.Contains(JumpTargetTag(offset))) {
      label_tags_.Add(JumpTargetTag(offset));
      new (label) Label();
    }
    if (mark) {
      MarkIndirectJumpTarget(offset);
    }
    return label;
  }
  bool IsJumpTarget(int offset) const {
    return label_tags_.Contains(JumpTargetTag(offset));
  }
  bool IsIndirectJumpTarget(int offset) const {
    return label_tags_.Contains(IndirectJumpTargetTag(offset));
  }
  void MarkIndirectJumpTarget(int offset) {
    label_tags_.Add(IndirectJumpTargetTag(offset));
  }

  Label* labels_;
  BitVector label_tags_;

  // Bytecode-register cache window analysis. Must run after PreVisit, whose
  // label_tags_ provide the window boundaries.
  void SelectRegCacheSlots();

#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE
  // Chosen before PreVisit; if non-empty, PreVisit labels all jump targets.
  BaselineAssembler::RegCachePoolChoice reg_cache_pool_;

  // Consumed with a monotonic cursor.
  RegCacheSlotRemaps reg_cache_remaps_{&zone_};
  size_t reg_cache_remap_cursor_ = 0;
#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE

#ifdef DEBUG
  friend class SaveAccumulatorScope;

  struct EffectState {
    bool may_have_deopted = false;
    bool accumulator_on_stack = false;
    bool safe_to_skip = false;

    void MayDeopt() {
      // If this check fails, you might need to update `BuiltinMayDeopt` if
      // applicable.
      DCHECK(!accumulator_on_stack);
      may_have_deopted = true;
    }

    void CheckEffect() { DCHECK(!may_have_deopted || safe_to_skip); }

    void clear() {
      DCHECK(!accumulator_on_stack);
      *this = EffectState();
    }
  } effect_state_;
#endif
};

class SaveAccumulatorScope final {
 public:
  SaveAccumulatorScope(BaselineCompiler* compiler,
                       BaselineAssembler* assembler);

  ~SaveAccumulatorScope();

 private:
#ifdef DEBUG
  BaselineCompiler* compiler_;
#endif
  BaselineAssembler* assembler_;
};

}  // namespace baseline
}  // namespace internal
}  // namespace v8

#endif  // V8_BASELINE_BASELINE_COMPILER_H_
