// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_REDUCER_H_
#define V8_MAGLEV_MAGLEV_REDUCER_H_

#include <algorithm>
#include <concepts>
#include <initializer_list>
#include <optional>
#include <utility>

#include "src/base/compiler-specific.h"
#include "src/base/functional/function-ref.h"
#include "src/base/logging.h"
#include "src/base/memcopy.h"
#include "src/codegen/bailout-reason.h"
#include "src/codegen/cpu-features.h"
#include "src/codegen/source-position.h"
#include "src/compiler/feedback-source.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-node-type.h"
#include "src/maglev/maglev-tracer.h"
#include "src/objects/js-objects.h"
#include "src/zone/zone-containers.h"

namespace v8 {
namespace internal {
namespace maglev {

enum class V8_NODISCARD EnsureTypeResult;
enum class V8_NODISCARD CheckTypeResult;
struct MaglevCallSiteInfo;
class MaglevGraphBuilder;
template <typename BaseT>
class MaglevReducer;
template <typename BaseT>
class Subgraph;
template <typename DerivedT, typename BaseT>
class SubgraphBase;
class ReduceResult;

enum class CpuOperation {
  kFloat16RawBitsConversion,
  kFloat64Round,
  kMathClz32,
};

// TODO(leszeks): Add a generic mechanism for marking nodes as optionally
// supported.
enum class StringAtOOBMode { kElement, kCharAt };

inline bool IsSupported(CpuOperation op) {
  switch (op) {
    case CpuOperation::kFloat16RawBitsConversion:
#if defined(V8_TARGET_ARCH_X64)
      return CpuFeatures::IsSupported(F16C) && CpuFeatures::IsSupported(AVX);
#elif defined(V8_TARGET_ARCH_ARM64)
      return true;
#elif defined(V8_TARGET_ARCH_IA32) || defined(V8_TARGET_ARCH_ARM) ||      \
    defined(V8_TARGET_ARCH_PPC64) || defined(V8_TARGET_ARCH_S390X) ||     \
    defined(V8_TARGET_ARCH_RISCV64) || defined(V8_TARGET_ARCH_RISCV32) || \
    defined(V8_TARGET_ARCH_LOONG64) || defined(V8_TARGET_ARCH_MIPS64)
      return false;
#else
#error "V8 does not support this architecture."
#endif

    case CpuOperation::kFloat64Round:
#if defined(V8_TARGET_ARCH_X64) || defined(V8_TARGET_ARCH_IA32)
      return CpuFeatures::IsSupported(SSE4_1) || CpuFeatures::IsSupported(AVX);
#elif defined(V8_TARGET_ARCH_ARM)
      return CpuFeatures::IsSupported(ARMv8);
#elif defined(V8_TARGET_ARCH_ARM64) || defined(V8_TARGET_ARCH_PPC64) ||   \
    defined(V8_TARGET_ARCH_S390X) || defined(V8_TARGET_ARCH_RISCV64) ||   \
    defined(V8_TARGET_ARCH_RISCV32) || defined(V8_TARGET_ARCH_LOONG64) || \
    defined(V8_TARGET_ARCH_MIPS64)
      return true;
#else
#error "V8 does not support this architecture."
#endif

    case CpuOperation::kMathClz32:
#if defined(V8_TARGET_ARCH_ARM64) || defined(V8_TARGET_ARCH_S390X) || \
    defined(V8_TARGET_ARCH_PPC64)
      return true;
#elif defined(V8_TARGET_ARCH_ARM)
      return CpuFeatures::IsSupported(ARMv8);
#elif defined(V8_TARGET_ARCH_X64)
      return CpuFeatures::IsSupported(LZCNT);
#elif defined(V8_TARGET_ARCH_RISCV64) || defined(V8_TARGET_ARCH_RISCV32)
      return CpuFeatures::IsSupported(ZBB);
#elif defined(V8_TARGET_ARCH_IA32) || defined(V8_TARGET_ARCH_PPC64) || \
    defined(V8_TARGET_ARCH_LOONG64) || defined(V8_TARGET_ARCH_MIPS64)
      return false;
#else
#error "V8 does not support this architecture."
#endif
  }
  UNREACHABLE();
}

enum class V8_NODISCARD BranchResult {
  kDefault,
  kAlwaysTrue,
  kAlwaysFalse,
  // Bailed out before evaluating the condition.
  kAbort,
};

// Reduces ToBoolean(x) when {type} is non-empty and consists solely of
// null/undefined (always falsy) and/or detectable JSReceivers (always truthy),
// invoking the matching callback and returning true.
template <typename OnConst, typename OnNotRoot, typename OnNotNullOrUndefined>
inline bool TryFoldToBooleanForNodeType(
    NodeType type, OnConst&& on_const, OnNotRoot&& on_not_root,
    OnNotNullOrUndefined&& on_not_null_or_undefined) {
  DCHECK(!IsEmptyNodeType(type));
  if (NodeTypeIsNullOrUndefined(type)) {
    on_const(false);
    return true;
  }
  if (!NodeTypeIs(type, UnionType(NodeType::kDetectableJSReceiver,
                                  NodeType::kNullOrUndefined))) {
    return false;
  }
  bool maybe_null = NodeTypeCanBe(type, NodeType::kNull);
  bool maybe_undefined = NodeTypeCanBe(type, NodeType::kUndefined);
  if (maybe_null && maybe_undefined) {
    on_not_null_or_undefined();
  } else if (maybe_null) {
    on_not_root(RootIndex::kNullValue);
  } else if (maybe_undefined) {
    on_not_root(RootIndex::kUndefinedValue);
  } else {
    on_const(true);
  }
  return true;
}

class V8_NODISCARD MaybeReduceResult {
 public:
  enum Kind {
    kDoneWithPayload = 0,  // No need to mask while returning the pointer.
    kDoneWithAbort,
    kDoneWithoutPayload,
    kFail,
  };

  MaybeReduceResult() : payload_(kFail) {}

  // NOLINTNEXTLINE
  MaybeReduceResult(Node* node) : payload_(node) { DCHECK_NOT_NULL(node); }

  static MaybeReduceResult Fail() { return MaybeReduceResult(kFail); }

  MaybeReduceResult(const MaybeReduceResult&) V8_NOEXCEPT = default;
  MaybeReduceResult& operator=(const MaybeReduceResult&) V8_NOEXCEPT = default;

  ValueNode* value() const {
    DCHECK(HasValue());
    Node* value = payload_.GetPointerWithKnownPayload(kDoneWithPayload);
    return value->Cast<ValueNode>();
  }
  bool HasValue() const {
    if (kind() == kDoneWithPayload) {
      Node* value = payload_.GetPointerWithKnownPayload(kDoneWithPayload);
      return value->Is<ValueNode>();
    }
    return false;
  }

  bool HasNode() const { return kind() == kDoneWithPayload; }

  Node* node() const {
    DCHECK(HasNode());
    return payload_.GetPointerWithKnownPayload(kDoneWithPayload);
  }

  // Either DoneWithValue, DoneWithoutValue or DoneWithAbort.
  bool IsDone() const { return !IsFail(); }

  // MaybeReduceResult failed.
  bool IsFail() const { return kind() == kFail; }

  // Done with a ValueNode.
  bool IsDoneWithValue() const { return HasValue(); }

  // Done with a Node.
  bool IsDoneWithPayload() const { return kind() == kDoneWithPayload; }

  // Done without producing a Node.
  bool IsDoneWithoutPayload() const { return kind() == kDoneWithoutPayload; }

  // Done with an abort (unconditional deopt, infinite loop in an inlined
  // function, etc)
  bool IsDoneWithAbort() const { return kind() == kDoneWithAbort; }

  // Done and not aborting.
  bool IsDoneWithoutAbort() const { return IsDone() && !IsDoneWithAbort(); }

  Kind kind() const { return payload_.GetPayload(); }

  inline ReduceResult Checked();

  base::PointerWithPayload<Node, Kind, 3> GetPayload() const {
    return payload_;
  }

 protected:
  explicit MaybeReduceResult(Kind kind) : payload_(kind) {}
  explicit MaybeReduceResult(base::PointerWithPayload<Node, Kind, 3> payload)
      : payload_(payload) {}
  base::PointerWithPayload<Node, Kind, 3> payload_;
};

class V8_NODISCARD ReduceResult : public MaybeReduceResult {
 public:
  // NOLINTNEXTLINE
  ReduceResult(Node* node) : MaybeReduceResult(node) {}

  // NOLINTNEXTLINE
  ReduceResult(BranchResult branch_result)
      : MaybeReduceResult(branch_result == BranchResult::kAbort
                              ? kDoneWithAbort
                              : kDoneWithoutPayload) {
    DCHECK(branch_result == BranchResult::kDefault ||
           branch_result == BranchResult::kAbort);
  }

  explicit ReduceResult(const MaybeReduceResult& other)
      : MaybeReduceResult(other.GetPayload()) {
    CHECK(!IsFail());
  }

  static ReduceResult Done(Node* node) { return ReduceResult(node); }
  static ReduceResult Done() { return ReduceResult(kDoneWithoutPayload); }
  static ReduceResult DoneWithAbort() { return ReduceResult(kDoneWithAbort); }

  bool IsDone() const { return true; }
  bool IsFail() const { return false; }
  bool IsDoneWithoutAbort() const { return !IsDoneWithAbort(); }
  ReduceResult Checked() { return *this; }

 protected:
  explicit ReduceResult(Kind kind) : MaybeReduceResult(kind) {}
};

inline ReduceResult MaybeReduceResult::Checked() { return ReduceResult(*this); }

#define RETURN_IF_DONE(result) \
  do {                         \
    auto res = (result);       \
    if (res.IsDone()) {        \
      return res.Checked();    \
    }                          \
  } while (false)

#define RETURN_IF_ABORT(result)             \
  do {                                      \
    if ((result).IsDoneWithAbort()) {       \
      return ReduceResult::DoneWithAbort(); \
    }                                       \
  } while (false)

#define CHECK_NO_ABORT(result)        \
  do {                                \
    MaybeReduceResult res = (result); \
    CHECK(res.IsDoneWithoutAbort());  \
  } while (false)

#define RETURN_IF_NOT_DONE_WITHOUT_ABORT(result) \
  do {                                           \
    auto res = (result);                         \
    if (!res.IsDoneWithoutAbort()) {             \
      return res;                                \
    }                                            \
  } while (false)

#define PROCESS_AND_RETURN_IF_DONE(result, value_processor) \
  do {                                                      \
    auto res = (result);                                    \
    if (res.IsDone()) {                                     \
      if (res.IsDoneWithValue()) {                          \
        value_processor(res.value());                       \
      }                                                     \
      return res.Checked();                                 \
    }                                                       \
  } while (false)

#define GET_VALUE(variable, result)                                    \
  do {                                                                 \
    MaybeReduceResult res = (result);                                  \
    CHECK(res.IsDoneWithValue());                                      \
    using T = std::remove_pointer_t<std::decay_t<decltype(variable)>>; \
    variable = res.value()->Cast<T>();                                 \
  } while (false)

#define RETURN_VALUE(result)          \
  do {                                \
    MaybeReduceResult res = (result); \
    CHECK(res.IsDoneWithValue());     \
    return res.value();               \
  } while (false)

#define GET_VALUE_OR_ABORT(variable, result)                           \
  do {                                                                 \
    MaybeReduceResult res = (result);                                  \
    if (res.IsDoneWithAbort()) {                                       \
      return ReduceResult::DoneWithAbort();                            \
    }                                                                  \
    DCHECK(res.IsDoneWithValue());                                     \
    using T = std::remove_pointer_t<std::decay_t<decltype(variable)>>; \
    variable = res.value()->Cast<T>();                                 \
  } while (false)

// Like GET_VALUE_OR_ABORT, but also returns if {result} is a Fail.
#define GET_VALUE_OR_BAIL(variable, result)                            \
  do {                                                                 \
    MaybeReduceResult res = (result);                                  \
    if (!res.IsDoneWithValue()) return res;                            \
    using T = std::remove_pointer_t<std::decay_t<decltype(variable)>>; \
    variable = res.value()->Cast<T>();                                 \
  } while (false)

#define GET_OPTVALUE_OR_ABORT(variable, result)            \
  do {                                                     \
    MaybeReduceResult res = (result);                      \
    if (res.IsDoneWithAbort()) {                           \
      return ReduceResult::DoneWithAbort();                \
    }                                                      \
    if (res.IsDoneWithValue()) {                           \
      using OptT = std::decay_t<decltype(variable)>;       \
      using ValT = typename OptT::value_type;              \
      using T = std::remove_pointer_t<std::decay_t<ValT>>; \
      variable = res.value()->Cast<T>();                   \
    } else {                                               \
      DCHECK(res.IsFail());                                \
      variable = std::nullopt;                             \
    }                                                      \
  } while (false)

// TODO(dmercadier): .Cast the result to the type of variable to avoid requiring
// callers to use a generic `Node*` type for {variable}.
#define GET_NODE_OR_ABORT(variable, result) \
  do {                                      \
    MaybeReduceResult res = (result);       \
    if (res.IsDoneWithAbort()) {            \
      return ReduceResult::DoneWithAbort(); \
    }                                       \
    DCHECK(res.IsDoneWithPayload());        \
    variable = res.node();                  \
  } while (false)

// Can be used for extracting a BasicBlock* from std::optional<BasicBlock*>.
#define GET_BLOCK_OR_ABORT(variable, result) \
  do {                                       \
    auto res = (result);                     \
    if (!res) {                              \
      return ReduceResult::DoneWithAbort();  \
    }                                        \
    variable = *res;                         \
    DCHECK_NOT_NULL(variable);               \
  } while (false)

#define ABORT_IF_EMPTY_TYPE(node)                 \
  if (IsEmptyNodeType(GetType(node))) {           \
    return BuildAbort(AbortReason::kUnreachable); \
  }

// Aborts the current block if {result} is kEmpty; otherwise assigns {variable}
// to (result == kTrue). Requires an unqualified BuildAbort in scope.
#define CHECK_TYPE_OR_ABORT(variable, result)       \
  do {                                              \
    CheckTypeResult res = (result);                 \
    if (res == CheckTypeResult::kEmpty) {           \
      return BuildAbort(AbortReason::kUnreachable); \
    }                                               \
    variable = (res == CheckTypeResult::kTrue);     \
  } while (false)

// Like CHECK_TYPE_OR_ABORT, but returns {} (Fail) if {result} is kFalse.
#define CHECK_TYPE_OR_BAIL(result)                    \
  do {                                                \
    switch (result) {                                 \
      case CheckTypeResult::kEmpty:                   \
        return BuildAbort(AbortReason::kUnreachable); \
      case CheckTypeResult::kFalse:                   \
        return {};                                    \
      case CheckTypeResult::kTrue:                    \
        break;                                        \
    }                                                 \
  } while (false)

// Like CHECK_TYPE_OR_ABORT, but returns {value} if {result} is kTrue.
// {value} is evaluated lazily (only when {result} is kTrue).
#define RETURN_IF_CHECK_TYPE(result, value)           \
  do {                                                \
    switch (result) {                                 \
      case CheckTypeResult::kEmpty:                   \
        return BuildAbort(AbortReason::kUnreachable); \
      case CheckTypeResult::kTrue:                    \
        return value;                                 \
      case CheckTypeResult::kFalse:                   \
        break;                                        \
    }                                                 \
  } while (false)

template <typename BaseT>
concept ReducerBaseWithKNA = requires(BaseT* b) { b->known_node_aspects(); };

template <typename BaseT>
concept ReducerBaseWithKNASetter =
    requires(BaseT* b, KnownNodeAspects::Ptr kna) {
      { b->TakeKnownNodeAspects() } -> std::same_as<KnownNodeAspects::Ptr>;
      b->set_known_node_aspects(std::move(kna));
    };

// Bases that can emit eager deopting nodes provide both an eager deopt frame
// and a predicate telling whether one is available at the current position.
template <typename BaseT>
concept ReducerBaseWithEagerDeopt = requires(BaseT* b) {
  b->GetDeoptFrameForEagerDeopt();
  b->CanEagerDeopt();
};

template <typename BaseT>
concept ReducerBaseWithAbruptBlockEnd =
    requires(BaseT* b, BasicBlock* block) { b->OnAbruptBlockEnd(block); };

template <typename BaseT>
concept ReducerBaseWithLazyDeopt = requires(BaseT* b) {
  b->GetDeoptFrameForLazyDeopt(false);
  // TODO(victorgomes): Bring exception handler logic to the reducer?
  b->AttachExceptionHandlerInfo(std::declval<Node*>());
};

template <typename BaseT>
concept ReducerBaseWithDeoptFrameScopeHooks = requires(BaseT* b) {
  b->OnBeginEagerDeoptFrameScope();
  b->OnEndDeoptFrameScope();
};

template <typename NodeT, typename BaseT>
concept ReducerBaseWithEffectTracking = requires(BaseT* b) {
  b->template MarkPossibleSideEffect<NodeT>(std::declval<NodeT*>());
};

template <typename BaseT>
concept ReducerBaseWithLoopEffectTracking =
    requires(BaseT* b) { b->loop_effects(); };

template <typename BaseT>
concept ReducerBaseCanBuildCall = requires(BaseT* b) {
  b->TryReduceCallForConstant(std::declval<compiler::JSFunctionRef>(),
                              std::declval<typename BaseT::CallArguments&>());
  b->BuildGenericCall(std::declval<ValueNode*>(),
                      std::declval<Call::TargetType>(),
                      std::declval<typename BaseT::CallArguments&>());
};

template <typename BaseT>
concept ReducerBaseHasTracing = requires(BaseT* b) { b->is_tracing(); };

template <typename BaseT>
concept ReducerBaseWithAllocationTracking = requires(BaseT* b) {
  b->TryBuildLoadTaggedFieldFromAllocation(std::declval<ValueNode*>(),
                                           std::declval<int>());
  b->TryGetNonEscapingAllocation(std::declval<ValueNode*>());
};

enum class UseReprHintRecording { kRecord, kDoNotRecord };

enum class BranchType { kBranchIfTrue, kBranchIfFalse };
enum class BranchSpecializationMode { kDefault, kAlwaysBoolean };

inline BranchType NegateBranchType(BranchType jump_type) {
  switch (jump_type) {
    case BranchType::kBranchIfTrue:
      return BranchType::kBranchIfFalse;
    case BranchType::kBranchIfFalse:
      return BranchType::kBranchIfTrue;
  }
  UNREACHABLE();
}

template <typename Derived>
class BranchBuilderBase {
 public:
  BranchType GetCurrentBranchType() const { return jump_type_; }
  void SwapTargets() { jump_type_ = NegateBranchType(jump_type_); }
  BranchResult AlwaysTrue() const { return derived().FromBool(true); }
  BranchResult AlwaysFalse() const { return derived().FromBool(false); }
  static BranchResult Abort() { return BranchResult::kAbort; }

 protected:
  bool ShouldJump(bool value) const {
    return jump_type_ ==
           (value ? BranchType::kBranchIfTrue : BranchType::kBranchIfFalse);
  }

  explicit BranchBuilderBase(BranchType jump_type) : jump_type_(jump_type) {}
  const Derived& derived() const { return *static_cast<const Derived*>(this); }
  BranchType jump_type_;
};

inline bool CompareInt32(int32_t lhs, int32_t rhs, Operation operation) {
  switch (operation) {
    case Operation::kEqual:
    case Operation::kStrictEqual:
      return lhs == rhs;
    case Operation::kLessThan:
      return lhs < rhs;
    case Operation::kLessThanOrEqual:
      return lhs <= rhs;
    case Operation::kGreaterThan:
      return lhs > rhs;
    case Operation::kGreaterThanOrEqual:
      return lhs >= rhs;
    default:
      UNREACHABLE();
  }
}

inline bool CompareUint32(uint32_t lhs, uint32_t rhs, Operation operation) {
  switch (operation) {
    case Operation::kEqual:
    case Operation::kStrictEqual:
      return lhs == rhs;
    case Operation::kLessThan:
      return lhs < rhs;
    case Operation::kLessThanOrEqual:
      return lhs <= rhs;
    case Operation::kGreaterThan:
      return lhs > rhs;
    case Operation::kGreaterThanOrEqual:
      return lhs >= rhs;
    default:
      UNREACHABLE();
  }
}

// CallArguments encapsulates the arguments of a JS-level call so that
// reducer code can read them uniformly regardless of where they came from.
//
// Two storage modes:
//   * kOwned: a SmallVector of ValueNode* owned by this object. Used at
//     bytecode-build time when arguments are gathered from a register list,
//     synthesised, or copied. Mutating helpers (set_receiver, PopReceiver,
//     PopSpread, PopArrayLikeArgument, ResizeDefaultArguments) operate on
//     this storage.
//   * kNodeView: a non-owning view over the input array of an existing
//     call node. No allocation. Used at graph-optimizer time when reducing
//     an existing Call / CallKnownBuiltin. Read-only; mutating helpers
//     DCHECK-fail.
class CallArguments {
 public:
  enum Mode {
    kDefault,
    kWithSpread,
    kWithArrayLike,
  };

  // === Owned constructors. ===
  CallArguments(ConvertReceiverMode receiver_mode,
                interpreter::RegisterList reglist,
                const InterpreterFrameState& frame, Mode mode = kDefault)
      : receiver_mode_(receiver_mode),
        mode_(mode),
        storage_(Storage::kOwned),
        args_(reglist.register_count()) {
    for (int i = 0; i < reglist.register_count(); i++) {
      args_[i] = frame.get(reglist[i]);
    }
    DCHECK_IMPLIES(args_.size() == 0,
                   receiver_mode == ConvertReceiverMode::kNullOrUndefined);
    DCHECK_IMPLIES(mode == kWithArrayLike,
                   receiver_mode == ConvertReceiverMode::kAny);
    DCHECK_IMPLIES(mode == kWithArrayLike, args_.size() == 2);
  }

  explicit CallArguments(ConvertReceiverMode receiver_mode)
      : receiver_mode_(receiver_mode),
        mode_(kDefault),
        storage_(Storage::kOwned),
        args_() {
    DCHECK_EQ(receiver_mode, ConvertReceiverMode::kNullOrUndefined);
  }

  CallArguments(ConvertReceiverMode receiver_mode,
                std::initializer_list<ValueNode*> args, Mode mode = kDefault)
      : receiver_mode_(receiver_mode),
        mode_(mode),
        storage_(Storage::kOwned),
        args_(args) {
    DCHECK_IMPLIES(mode != kDefault,
                   receiver_mode == ConvertReceiverMode::kAny);
    DCHECK_IMPLIES(mode == kWithArrayLike, args_.size() == 2);
    CheckArgumentsAreNotConversionNodes();
  }

  CallArguments(ConvertReceiverMode receiver_mode,
                base::SmallVector<ValueNode*, 8>&& args, Mode mode = kDefault)
      : receiver_mode_(receiver_mode),
        mode_(mode),
        storage_(Storage::kOwned),
        args_(std::move(args)) {
    DCHECK_IMPLIES(mode != kDefault,
                   receiver_mode == ConvertReceiverMode::kAny);
    DCHECK_IMPLIES(mode == kWithArrayLike, args_.size() == 2);
    CheckArgumentsAreNotConversionNodes();
  }

  explicit CallArguments(Call* call)
      : receiver_mode_(call->receiver_mode()),
        mode_(kDefault),
        storage_(Storage::kNodeView),
        node_view_call_(call),
        node_view_args_start_(Call::kFixedInputCount + 1),
        node_view_args_count_(call->num_args() - 1),
        node_view_receiver_(receiver_mode_ ==
                                    ConvertReceiverMode::kNullOrUndefined
                                ? nullptr
                                : call->arg(0).node()) {
    DCHECK_GE(call->num_args(), 1);  // Always at least the receiver slot.
  }

  explicit CallArguments(CallKnownBuiltin* call)
      : receiver_mode_(ConvertReceiverMode::kNotNullOrUndefined),
        mode_(kDefault),
        storage_(Storage::kNodeView),
        node_view_call_(call),
        node_view_args_start_(CallKnownBuiltin::kFixedInputCount),
        node_view_args_count_(call->num_args()),
        node_view_receiver_(call->ReceiverInput().node()) {}

  ValueNode* receiver() const {
    if (storage_ == Storage::kNodeView) {
      return node_view_receiver_ ? node_view_receiver_->Unwrap() : nullptr;
    }
    if (receiver_mode_ == ConvertReceiverMode::kNullOrUndefined) {
      return nullptr;
    }
    return args_[0];
  }

  size_t count() const {
    if (storage_ == Storage::kNodeView) return node_view_args_count_;
    DCHECK_LE(index_offset(), args_.size());
    return args_.size() - index_offset();
  }

  size_t count_with_receiver() const { return count() + 1; }

  ValueNode* operator[](size_t i) const {
    if (storage_ == Storage::kNodeView) {
      if (i >= static_cast<size_t>(node_view_args_count_)) return nullptr;
      return node_view_call_->input(node_view_args_start_ + static_cast<int>(i))
          .node()
          ->Unwrap();
    }
    i += index_offset();
    if (i >= args_.size()) return nullptr;
    return args_[i];
  }

  Mode mode() const { return mode_; }
  ConvertReceiverMode receiver_mode() const { return receiver_mode_; }

  ValueNode* array_like_argument() {
    DCHECK_EQ(mode_, kWithArrayLike);
    DCHECK_GT(count(), 0);
    return (*this)[count() - 1];
  }

  ValueNode* spread() {
    DCHECK_EQ(mode_, kWithSpread);
    DCHECK_GT(count(), 0);
    return (*this)[count() - 1];
  }

  ValueNode** begin() {
    DCHECK_EQ(storage_, Storage::kOwned);
    return args_.begin() + index_offset();
  }
  const ValueNode* const* begin() const {
    DCHECK_EQ(storage_, Storage::kOwned);
    return args_.begin() + index_offset();
  }
  ValueNode** end() {
    DCHECK_EQ(storage_, Storage::kOwned);
    return args_.end();
  }
  const ValueNode* const* end() const {
    DCHECK_EQ(storage_, Storage::kOwned);
    return args_.end();
  }

  void set_receiver(ValueNode* receiver) {
    DCHECK_EQ(storage_, Storage::kOwned);
    if (receiver_mode_ == ConvertReceiverMode::kNullOrUndefined) {
      args_.insert(args_.data(), receiver);
      receiver_mode_ = ConvertReceiverMode::kAny;
    } else {
      DCHECK(!receiver->is_conversion());
      args_[0] = receiver;
    }
  }

  void PopArrayLikeArgument() {
    DCHECK_EQ(storage_, Storage::kOwned);
    DCHECK_EQ(mode_, kWithArrayLike);
    DCHECK_GT(count(), 0);
    args_.pop_back();
  }

  void PopSpread() {
    DCHECK_EQ(storage_, Storage::kOwned);
    DCHECK_EQ(mode_, kWithSpread);
    DCHECK_GT(count(), 0);
    args_.pop_back();
  }

  void ResizeDefaultArguments(size_t new_count) {
    DCHECK_EQ(storage_, Storage::kOwned);
    DCHECK_EQ(mode_, kDefault);
    DCHECK_GT(count(), new_count);
    args_.resize(new_count + index_offset());
    DCHECK_EQ(count(), new_count);
  }

  void PopReceiver(ConvertReceiverMode new_receiver_mode) {
    DCHECK_EQ(storage_, Storage::kOwned);
    DCHECK_NE(receiver_mode_, ConvertReceiverMode::kNullOrUndefined);
    DCHECK_NE(new_receiver_mode, ConvertReceiverMode::kNullOrUndefined);
    DCHECK_GT(args_.size(), 0);  // We have at least a receiver to pop!
    size_t new_args_size_in_bytes = (args_.size() - 1) * sizeof(args_[0]);
    MemMove(args_.data(), args_.data() + 1, new_args_size_in_bytes);
    args_.pop_back();

    // If there is no non-receiver argument to become the new receiver,
    // consider the new receiver to be known undefined.
    receiver_mode_ = args_.empty() ? ConvertReceiverMode::kNullOrUndefined
                                   : new_receiver_mode;
  }

 private:
  enum class Storage { kOwned, kNodeView };

  ConvertReceiverMode receiver_mode_;
  Mode mode_;
  Storage storage_;
  // Owned-mode storage. Empty in kNodeView mode.
  base::SmallVector<ValueNode*, 8> args_;
  // Node-view-mode storage. Unused in kOwned mode.
  NodeBase* node_view_call_ = nullptr;
  int node_view_args_start_ = 0;
  int node_view_args_count_ = 0;
  ValueNode* node_view_receiver_ = nullptr;

  int index_offset() const {
    return receiver_mode_ == ConvertReceiverMode::kNullOrUndefined ? 0 : 1;
  }

  void CheckArgumentsAreNotConversionNodes() {
#ifdef DEBUG
    // Arguments can leak to the interpreter frame if the call is inlined,
    // conversions should be stored in known_node_aspects/NodeInfo.
    for (ValueNode* arg : args_) {
      DCHECK(!arg->is_conversion());
    }
#endif  // DEBUG
  }
};

class BasicBlockPosition {
 public:
  static BasicBlockPosition Start() { return BasicBlockPosition(0); }
  static BasicBlockPosition End() { return BasicBlockPosition(-1); }
  static BasicBlockPosition At(int index) { return BasicBlockPosition(index); }
  inline friend bool operator==(const BasicBlockPosition& lhs,
                                const BasicBlockPosition& rhs);

  bool is_at_end() const { return index_ == kEnd; }

  int index() const { return index_; }

 private:
  int index_;
  static constexpr int kEnd = -1;
  explicit constexpr BasicBlockPosition(int index) : index_(index) {}
};

inline bool operator==(const BasicBlockPosition& lhs,
                       const BasicBlockPosition& rhs) {
  return lhs.index_ == rhs.index_;
}

template <typename BaseT>
class MaglevReducer {
 public:
  // Pushes a continuation deopt frame onto the current lazy deopt frame
  // chain: nodes created while the scope is live get their lazy deopt frame
  // wrapped with this continuation. The frame data construction is shared
  // across reducer bases; the caller passes everything the frame needs (bases
  // may additionally implement the ReducerBaseWithDeoptFrameScopeHooks
  // hooks).
  class V8_NODISCARD LazyDeoptFrameScope {
   public:
    LazyDeoptFrameScope(MaglevReducer* reducer, ValueNode* context,
                        Builtin continuation,
                        compiler::OptionalJSFunctionRef maybe_js_target = {},
                        base::Vector<ValueNode* const> parameters = {});
    LazyDeoptFrameScope(MaglevReducer* reducer, ValueNode* context,
                        ValueNode* receiver, const MaglevCompilationUnit& unit,
                        SourcePosition position);
    ~LazyDeoptFrameScope();

    LazyDeoptFrameScope* parent() const { return parent_; }
    const DeoptFrame::FrameData& data() const { return data_; }

   private:
    MaglevReducer* reducer_;
    DeoptFrame::FrameData data_;
    LazyDeoptFrameScope* parent_;
  };

  // Pushes an eager deopt continuation frame: eager deopts of nodes created
  // while the scope is live resume in the continuation instead of
  // re-executing the current bytecode.
  class V8_NODISCARD EagerDeoptFrameScope {
   public:
    // Eager continuations never chain. By default a scope must not be created
    // while another one is live. kShadowEnclosing replaces the enclosing scope
    // for this scope's lifetime.
    enum Nesting { kMustBeOutermost, kShadowEnclosing };

    EagerDeoptFrameScope(MaglevReducer* reducer, ValueNode* context,
                         Builtin continuation,
                         compiler::OptionalJSFunctionRef maybe_js_target = {},
                         base::Vector<ValueNode* const> parameters = {},
                         Nesting nesting = kMustBeOutermost);
    ~EagerDeoptFrameScope();

    LazyDeoptFrameScope* parent() const { return parent_; }
    const DeoptFrame::FrameData& data() const { return data_; }

   private:
    MaglevReducer* reducer_;
    DeoptFrame::FrameData data_;
    // An eager deopt continuation's parent has to be a lazy deopt
    // continuation, because we want to continue _after_ the eager deopt
    // continuation completes.
    LazyDeoptFrameScope* parent_;
    // The shadowed enclosing scope, restored on destruction.
    EagerDeoptFrameScope* previous_;
  };

  LazyDeoptFrameScope* current_lazy_deopt_scope() const {
    return current_lazy_deopt_scope_;
  }

  EagerDeoptFrameScope* current_eager_deopt_scope() const {
    return current_eager_deopt_scope_;
  }

  // Whether an eager deopt frame is available at the current position, ie,
  // whether a reduction is allowed to emit nodes that can eager deopt. This is
  // always the case while building the graph, but not while optimizing it: a
  // node that only has lazy deopt info has no eager deopt frame to clone, and
  // its lazy deopt frame cannot be used instead, since that one describes the
  // state *after* the bytecode rather than the state needed to re-execute it.
  bool CanEagerDeopt() const {
    if constexpr (ReducerBaseWithEagerDeopt<BaseT>) {
      return base_->CanEagerDeopt();
    } else {
      return false;
    }
  }

  MaglevReducer(BaseT* base, Graph* graph,
                MaglevCompilationUnit* compilation_unit = nullptr)
      : base_(base),
        graph_(graph),
        zone_(graph->zone()),
        broker_(graph->broker()),
        current_provenance_{compilation_unit, BytecodeOffset::None(),
                            SourcePosition::Unknown()},
#ifdef DEBUG
        new_nodes_current_period_(zone()),
#endif  // DEBUG
        new_nodes_at_(zone()),
        new_nodes_at_end_(zone()) {
    new_nodes_at_.reserve(8);
    new_nodes_at_end_.reserve(32);
  }

  ~MaglevReducer() {
    DCHECK(new_nodes_at_.empty());
    DCHECK(new_nodes_at_end_.empty());
  }

  static enum CheckType GetCheckType(NodeType type) {
    if (NodeTypeIs(type, NodeType::kAnyHeapObject)) {
      return CheckType::kOmitHeapObjectCheck;
    } else {
      return CheckType::kCheckHeapObject;
    }
  }

  ReduceResult BuildCheckMaps(
      ValueNode* object, base::Vector<const compiler::MapRef> maps,
      std::optional<ValueNode*> map = std::nullopt,
      bool has_deprecated_map_without_migration_target = false,
      bool migration_done_outside = false);

  ReduceResult BuildCheckValueByReference(ValueNode* context, ValueNode* node,
                                          compiler::HeapObjectRef ref,
                                          DeoptimizeReason reason);

  MaybeReduceResult TryBuildLoadFixedArrayElementConstantIndex(
      ValueNode* elements, int32_t index, LoadType type);

  template <typename FixedArrayT>
  MaybeReduceResult AbortIfInvalidFixedArrayIndex(int32_t index);
  template <typename FixedArrayT>
  MaybeReduceResult AbortIfInvalidFixedArrayIndex(ValueNode* index);

  // Add a new node with a dynamic set of inputs which are initialized by the
  // `post_create_input_initializer` function before the node is added to the
  // graph.
  template <typename NodeT, typename Function, typename... Args>
  ReduceResult AddNewNode(size_t input_count,
                          Function&& post_create_input_initializer,
                          Args&&... args);
  // Add a new node with a static set of inputs.
  template <typename NodeT, typename... Args>
  ReduceResult AddNewNode(std::initializer_list<ValueNode*> inputs,
                          Args&&... args);
  template <typename NodeT, typename... Args>
  NodeT* AddUnbufferedNewNodeNoInputConversion(
      BasicBlock* block, std::initializer_list<ValueNode*> inputs,
      Args&&... args);
  // Add a new node with a static set of inputs.
  template <typename NodeT, typename... Args>
  NodeT* AddNewNodeNoInputConversion(std::initializer_list<ValueNode*> inputs,
                                     Args&&... args);
  template <typename ControlNodeT, typename... Args>
  ReduceResult AddNewControlNode(std::initializer_list<ValueNode*> inputs,
                                 Args&&... args);

  void AddInitializedNodeToGraph(Node* node);

  // TODO(marja): When we have C++26, `inputs` can be std::span<ValueNode*>,
  // since std::intializer_list can be converted to std::span.
  template <typename NodeT, typename InputsT>
  ReduceResult SetNodeInputs(NodeT* node, InputsT inputs);

  ReduceResult EmitUnconditionalDeopt(DeoptimizeReason reason);
  ReduceResult BuildAbort(AbortReason reason);
  ReduceResult EmitThrow(Throw::Function function, ValueNode* input = nullptr);

  template <class T>
  compiler::OptionalRef<typename compiler::ref_traits<T>::ref_type>
  TryGetConstant(ValueNode* node, ValueNode** constant_node = nullptr) {
    compiler::OptionalHeapObjectRef ref =
        TryGetHeapObjectConstant(node, constant_node);
    if constexpr (std::is_same_v<T, HeapObject>) {
      return ref;
    }
    if (!ref.has_value() || !ref->Is<T>()) return {};
    return ref->As<T>();
  }

  std::optional<int32_t> TryGetInt32Constant(ValueNode* value);
  std::optional<uint32_t> TryGetUint32Constant(ValueNode* value);
  std::optional<intptr_t> TryGetIntPtrConstant(ValueNode* value);
  std::optional<Float64> TryGetFloat64Constant(ValueNode* value,
                                               NodeType assumed_input_type) {
    return TryGetFloatConstantImpl<UseRepresentation::kFloat64>(
        value, assumed_input_type);
  }
  std::optional<Float64> TryGetHoleyFloat64Constant(
      ValueNode* value, NodeType assumed_input_type) {
    return TryGetFloatConstantImpl<UseRepresentation::kHoleyFloat64>(
        value, assumed_input_type);
  }

  template <typename MapContainer>
  MaybeReduceResult TryFoldCheckConstantMaps(ValueNode* object,
                                             const MapContainer& maps);
  template <typename MapContainer>
  MaybeReduceResult TryFoldCheckConstantMaps(compiler::MapRef map,
                                             const MapContainer& maps);
  template <typename MapContainer>
  MaybeReduceResult TryFoldCheckMaps(ValueNode* object, ValueNode* object_map,
                                     const MapContainer& maps,
                                     KnownMapsMerger<MapContainer>& merger);
  MaybeReduceResult TryFoldCheckHomomorphicMap(ValueNode* object,
                                               compiler::NameRef name,
                                               int handler_value);
  MaybeReduceResult TryFoldObjectIsArray(ValueNode* node);
  MaybeReduceResult TryFoldTestUndetectable(ValueNode* value);
  template <bool flip>
  MaybeReduceResult TryFoldToBoolean(ValueNode* value);

  enum InferHasInPrototypeChainResult {
    kMayBeInPrototypeChain,
    kIsInPrototypeChain,
    kIsNotInPrototypeChain
  };
  InferHasInPrototypeChainResult InferHasInPrototypeChain(
      ValueNode* receiver, compiler::HeapObjectRef prototype);
  MaybeReduceResult TryBuildFastHasInPrototypeChain(
      ValueNode* object, compiler::HeapObjectRef prototype);
  // Bound functions are unwrapped recursively; cap how deep we follow the
  // bound_target_function chain to bound both graph size and stack usage.
  static constexpr int kMaxBoundFunctionDepth = 5;
  MaybeReduceResult TryBuildFastOrdinaryHasInstance(
      ValueNode* context, ValueNode* object, compiler::JSObjectRef callable,
      ValueNode* callable_node_if_not_constant,
      int max_depth = kMaxBoundFunctionDepth);
  MaybeReduceResult TryBuildFastInstanceOf(
      ValueNode* context, ValueNode* object, compiler::JSObjectRef callable_ref,
      ValueNode* callable_node, int max_depth = kMaxBoundFunctionDepth);
  MaybeReduceResult TryBuildFastInstanceOfWithFeedback(
      ValueNode* context, ValueNode* object, ValueNode* callable,
      compiler::FeedbackSource feedback_source);
  bool CanElideResolvePromiseThenLookup(ValueNode* value);

  ReduceResult BuildSmiUntag(ValueNode* node);
  ReduceResult BuildCheckSmi(ValueNode* object);
  ReduceResult BuildCheckString(ValueNode* object);
  MaybeReduceResult TryFoldCheckNotHole(ValueNode* node);
  MaybeReduceResult TryFoldConvertHoleToUndefined(ValueNode* node);

  ReduceResult BuildTaggedEqual(ValueNode* lhs, ValueNode* rhs);
  ReduceResult BuildTaggedEqual(ValueNode* lhs, RootIndex rhs_index);
  ReduceResult BuildReceiverOrNullOrUndefinedEqual(ValueNode* lhs,
                                                   ValueNode* rhs);
  ReduceResult BuildTestUndetectable(ValueNode* value);

  ReduceResult BuildSameValue(ValueNode* lhs, ValueNode* rhs);
  ReduceResult BuildNumberSameValue(ValueNode* lhs, ValueNode* rhs);
  bool IsNeitherNaNNorZero(ValueNode* node);

  ReduceResult TryBuildCheckInt32Condition(ValueNode* lhs, ValueNode* rhs,
                                           AssertCondition condition,
                                           DeoptimizeReason reason);

  compiler::OptionalObjectRef TryFoldLoadConstantDataField(
      compiler::JSObjectRef holder,
      compiler::PropertyAccessInfo const& access_info);

  ReduceResult BuildNumberOrOddballToFloat64(ValueNode* node,
                                             NodeType assumed_input_type);
  ReduceResult BuildNumberOrOddballToHoleyFloat64(ValueNode* node,
                                                  NodeType assumed_input_type);

  ReduceResult BuildOrdinaryHasInstance(
      ValueNode* context, ValueNode* object, compiler::JSObjectRef callable,
      ValueNode* callable_node_if_not_constant,
      int max_depth = kMaxBoundFunctionDepth);

  template <bool flip = false>
  ReduceResult BuildToBoolean(ValueNode* value);

  template <Builtin kBuiltin>
  void SetCallBuiltinFeedback(CallBuiltin* call_builtin,
                              compiler::FeedbackSource const& feedback,
                              CallBuiltin::FeedbackSlotType slot_type);

  template <Builtin kBuiltin>
  CallBuiltin* BuildCallBuiltin(std::initializer_list<ValueNode*> inputs);
  template <Builtin kBuiltin>
  CallBuiltin* BuildCallBuiltin(ValueNode* context,
                                std::initializer_list<ValueNode*> inputs);
  template <Builtin kBuiltin>
  CallBuiltin* BuildCallBuiltin(std::initializer_list<ValueNode*> inputs,
                                compiler::FeedbackSource const& feedback,
                                CallBuiltin::FeedbackSlotType slot_type);
  template <Builtin kBuiltin>
  CallBuiltin* BuildCallBuiltin(ValueNode* context,
                                std::initializer_list<ValueNode*> inputs,
                                compiler::FeedbackSource const& feedback,
                                CallBuiltin::FeedbackSlotType slot_type);

  template <Builtin kBuiltin>
  ReduceResult BuildCallBuiltinWithTaggedInputs(
      std::initializer_list<ValueNode*> inputs);
  template <Builtin kBuiltin>
  ReduceResult BuildCallBuiltinWithTaggedInputs(
      ValueNode* context, std::initializer_list<ValueNode*> inputs);
  template <Builtin kBuiltin>
  ReduceResult BuildCallBuiltinWithTaggedInputs(
      std::initializer_list<ValueNode*> inputs,
      compiler::FeedbackSource const& feedback,
      CallBuiltin::FeedbackSlotType slot_type);
  template <Builtin kBuiltin>
  ReduceResult BuildCallBuiltinWithTaggedInputs(
      ValueNode* context, std::initializer_list<ValueNode*> inputs,
      compiler::FeedbackSource const& feedback,
      CallBuiltin::FeedbackSlotType slot_type);

  ReduceResult BuildCallKnownJSFunction(
      JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
      ValueNode* tagged_function, ValueNode* tagged_context,
      ValueNode* tagged_receiver, ValueNode* tagged_new_target, int arg_count,
      base::FunctionRef<ReduceResult(int)> get_arg,
      compiler::FeedbackSource const& feedback_source);

#if V8_ENABLE_WEBASSEMBLY
  bool CanInlineJSToWasmWrapper(JSDispatchHandle dispatch_handle);
#endif  // V8_ENABLE_WEBASSEMBLY

  compiler::OptionalStringRef GetStringFromInt32(int32_t value);

  MaybeReduceResult TryFoldNumberToString(ValueNode* value);

  // Get a tagged representation node whose value is equivalent to the given
  // node.
  ReduceResult GetTaggedValue(ValueNode* value,
                              UseReprHintRecording record_use_repr_hint =
                                  UseReprHintRecording::kRecord);

  ReduceResult GetSmiValue(ValueNode* value,
                           UseReprHintRecording record_use_repr_hint =
                               UseReprHintRecording::kRecord);

  uint32_t NewObjectId() { return graph()->NewObjectId(); }

  VirtualObject* CreateHeapNumber(ValueNode* value);
  VirtualObject* CreateUninitializedHeapNumber();
  VirtualObject* CreateJSObject(compiler::MapRef map);
  VirtualObject* CreateConsString(ValueNode* map, ValueNode* length,
                                  ValueNode* first, ValueNode* second);
  ReduceResult CreateJSArray(compiler::MapRef map, int instance_size,
                             ValueNode* length);
  VirtualObject* CreateJSArrayIterator(compiler::MapRef map,
                                       ValueNode* iterated_object,
                                       IterationKind kind);
  VirtualObject* CreateJSConstructor(compiler::JSFunctionRef constructor);
  VirtualObject* CreateJSFunction(
      compiler::MapRef map,
      compiler::SharedFunctionInfoRef shared_function_info,
      compiler::FeedbackCellRef feedback_cell, ValueNode* context,
      ValueNode* dispatch_handle,
      compiler::OptionalContextRef specialization_context,
      ContextScopeInfo context_scope_info);
  VirtualObject* CreateFixedArray(base::Vector<ValueNode* const> values);
  // Picks VirtualHoleyFixedDoubleArrayShape iff any value is a HoleyFloat64
  // (i.e. a hole or undefined constant), VirtualFixedDoubleArrayShape
  // otherwise.
  VirtualObject* CreateFixedDoubleArray(base::Vector<ValueNode* const> values);
  // Shape must be VirtualFixedDoubleArrayShape when values cannot contain
  // holes, or VirtualHoleyFixedDoubleArrayShape otherwise.
  template <typename Shape>
  VirtualObject* CreateFixedDoubleArray(base::Vector<ValueNode* const> values);
  VirtualObject* CreateContext(compiler::MapRef map, int length,
                               compiler::ScopeInfoRef scope_info,
                               ValueNode* previous_context,
                               ValueNode* extension = nullptr);
  VirtualObject* CreateArgumentsObject(compiler::MapRef map, ValueNode* length,
                                       ValueNode* elements,
                                       std::optional<ValueNode*> callee = {});
  VirtualObject* CreateMappedArgumentsElements(compiler::MapRef map,
                                               int mapped_count,
                                               ValueNode* context,
                                               ValueNode* unmapped_elements);
  VirtualObject* CreateRegExpLiteralObject(
      compiler::MapRef map, compiler::RegExpBoilerplateDescriptionRef literal);
  VirtualObject* CreateJSGeneratorObject(compiler::MapRef map,
                                         int instance_size, ValueNode* context,
                                         ValueNode* closure,
                                         ValueNode* receiver,
                                         ValueNode* register_file);
  VirtualObject* CreateJSAsyncFunctionObject(ValueNode* context,
                                             ValueNode* closure,
                                             ValueNode* receiver,
                                             ValueNode* register_file,
                                             ValueNode* promise);
  VirtualObject* CreateJSIteratorResult(compiler::MapRef map, ValueNode* value,
                                        ValueNode* done);
  VirtualObject* CreateJSStringIterator(compiler::MapRef map,
                                        ValueNode* string);
  VirtualObject* CreateJSCollectionIterator(compiler::MapRef map,
                                            ValueNode* table);
  VirtualObject* CreateJSStringWrapper(ValueNode* value);
  VirtualObject* CreateJSPromiseObject();
  VirtualObject* CreateAsyncResumeTask(ValueNode* generator, ValueNode* value,
                                       ValueNode* kind);

  ReduceResult BuildLoadTaggedField(
      ValueNode* object, uint32_t offset, NodeType type = NodeType::kUnknown,
      PropertyConstness constness = PropertyConstness::kMutable,
      PropertyKey key = PropertyKey::None(),
      IsArrayLength is_array_length = IsArrayLength::kNo,
      compiler::OptionalMapRef stable_field_map = {});

  ReduceResult BuildLoadFixedDoubleArrayElement(ValueNode* elements,
                                                ValueNode* index);

  ReduceResult BuildStoreTaggedField(
      ValueNode* object, ValueNode* value, int offset,
      StoreTaggedMode store_mode,
      PropertyKey property_key = PropertyKey::None(),
      MaybeAssignedFlag maybe_assigned = kMaybeAssigned);

  ReduceResult BuildStoreTaggedFieldNoWriteBarrier(
      ValueNode* object, ValueNode* value, int offset,
      StoreTaggedMode store_mode,
      PropertyKey property_key = PropertyKey::None());

  ReduceResult BuildStoreTrustedPointerField(ValueNode* object,
                                             ValueNode* value, int offset,
                                             TrustedPointerTag tag,
                                             StoreTaggedMode store_mode);

  ReduceResult BuildStoreMap(ValueNode* object, compiler::MapRef map,
                             StoreMap::Kind kind);

  ReduceResult BuildInlinedAllocation(
      VirtualObject* object,
      AllocationType allocation_type = AllocationType::kYoung);
  ReduceResult BuildAndAllocateJSArrayIterator(ValueNode* array,
                                               IterationKind iteration_kind);

  MaybeAssignedFlag GetContextMaybeAssigned(compiler::ScopeInfoRef scope_info,
                                            int index, VariableMode* mode);
  MaybeReduceResult TryGetParentContext(ValueNode* node);
  MaybeReduceResult TryGetConstantContextValue(
      ValueNode* context, int offset, MaybeAssignedFlag assigned,
      VariableMode mode = VariableMode::kVar);

  bool CanElideWriteBarrier(ValueNode* object, ValueNode* value);

  // Get an Int32 representation node whose value is equivalent to the given
  // node.
  //
  // Deopts if the value is not exactly representable as an Int32.
  ReduceResult GetInt32(ValueNode* value, bool can_be_heap_number = false);

  // This does not emit any conversion.
  ValueNode* TryGetInt32(ValueNode* value);

  // Get an Int32 representation node whose value is equivalent to the ToInt32
  // truncation of the given node (including a ToNumber call). Only trivial
  // ToNumber is allowed -- values that are already numeric, and optionally
  // oddballs.
  //
  // Deopts if the ToNumber is non-trivial.
  ReduceResult GetTruncatedInt32ForToNumber(ValueNode* value,
                                            NodeType assumed_input_type);

  // Get a Float64 representation node whose value is equivalent to the given
  // node.
  //
  // Deopts if the value is not exactly representable as a Float64.
  ReduceResult GetFloat64(ValueNode* value);

  // This does not emit any conversion.
  ValueNode* TryGetFloat64(ValueNode* value);

  ReduceResult GetFloat64ForToNumber(ValueNode* value,
                                     NodeType assumed_input_type);

  // This does not emit any conversion.
  ValueNode* TryGetFloat64ForToNumber(ValueNode* value,
                                      NodeType assumed_input_type);

  ReduceResult GetHoleyFloat64(ValueNode* value);

  ReduceResult GetHoleyFloat64ForToNumber(ValueNode* value,
                                          NodeType assumed_input_type);

  ReduceResult EnsureInt32(ValueNode* value, bool can_be_heap_number = false);

  BasicBlock* current_block() const { return current_block_; }
  void set_current_block(BasicBlock* block) {
    DCHECK(new_nodes_at_.empty());
    DCHECK(new_nodes_at_end_.empty());
    current_block_ = block;
  }

  const MaglevGraphLabeller::Provenance& current_provenance() const {
    return current_provenance_;
  }

  void SetBytecodeOffset(int offset) {
    current_provenance_.bytecode_offset = BytecodeOffset(offset);
  }

  void SetSourcePosition(int pos, int inlining_id) {
    current_provenance_.position = SourcePosition(pos, inlining_id);
  }

  void SetStartSourcePosition(int inlining_id) {
    SetSourcePosition(
        current_provenance_.unit->shared_function_info().StartPosition(),
        inlining_id);
  }

  void SetCurrentProvenance(MaglevGraphLabeller::Provenance provenance) {
    current_provenance_ = provenance;
  }

  void RegisterNode(NodeBase* node) {
    graph_labeller()->RegisterNode(node, current_provenance_);
  }

  bool has_graph_labeller() const { return graph()->has_graph_labeller(); }
  MaglevGraphLabeller* graph_labeller() const {
    return graph()->graph_labeller();
  }

  maglev::Tracer tracer() const {
    return maglev::Tracer(graph()->compilation_info());
  }

  // This indicates that the reducer base has tracing enabled.
  bool is_tracing() const {
    if constexpr (ReducerBaseHasTracing<BaseT>) {
      return base_->is_tracing();
    }
    return false;
  }

  // This indicates it passes the function filter and this compilation _can_ be
  // traced if some tracing flag is enabled.
  bool is_tracing_enabled() const { return graph()->is_tracing_enabled(); }

  // TODO(victorgomes): Delete these access (or move to private) when the
  // speculation scope is moved inside MaglevReducer.
  compiler::FeedbackSource current_speculation_feedback() const {
    return current_speculation_feedback_;
  }
  void set_current_speculation_feedback(
      compiler::FeedbackSource feedback_source) {
    current_speculation_feedback_ = feedback_source;
  }

  SpeculationMode current_speculation_mode() const {
    return current_speculation_mode_;
  }
  void set_current_speculation_mode(SpeculationMode mode) {
    current_speculation_mode_ = mode;
  }
  bool CanSpeculateCall() const {
    return current_speculation_mode_ == SpeculationMode::kAllowSpeculation;
  }
  bool CanSpeculateCall(
      std::initializer_list<SpeculationMode> supported_modes) const {
    return CanSpeculateCall() ||
           std::find(supported_modes.begin(), supported_modes.end(),
                     current_speculation_mode_) != supported_modes.end();
  }

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
#define CONTINUATION_PRESERVED_EMBEDDER_DATA_LIST(V) \
  V(GetContinuationPreservedEmbedderData)            \
  V(SetContinuationPreservedEmbedderData)
#else
#define CONTINUATION_PRESERVED_EMBEDDER_DATA_LIST(V)
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

#define MAGLEV_REDUCER_BUILTIN(V)              \
  V(ArrayIndexOf)                              \
  V(ArrayIncludes)                             \
  V(ArrayIsArray)                              \
  V(ArrayPrototypeAt)                          \
  V(ArrayPrototypeEntries)                     \
  V(ArrayPrototypeKeys)                        \
  V(ArrayPrototypeValues)                      \
  V(DataViewPrototypeGetFloat16)               \
  V(DataViewPrototypeGetFloat32)               \
  V(DataViewPrototypeGetFloat64)               \
  V(DataViewPrototypeGetInt16)                 \
  V(DataViewPrototypeGetInt32)                 \
  V(DataViewPrototypeGetInt8)                  \
  V(DataViewPrototypeGetUint16)                \
  V(DataViewPrototypeGetUint32)                \
  V(DataViewPrototypeGetUint8)                 \
  V(DataViewPrototypeSetFloat16)               \
  V(DataViewPrototypeSetFloat32)               \
  V(DataViewPrototypeSetFloat64)               \
  V(DataViewPrototypeSetInt16)                 \
  V(DataViewPrototypeSetInt32)                 \
  V(DataViewPrototypeSetInt8)                  \
  V(DataViewPrototypeSetUint16)                \
  V(DataViewPrototypeSetUint32)                \
  V(DataViewPrototypeSetUint8)                 \
  V(DatePrototypeGetDate)                      \
  V(DatePrototypeGetDay)                       \
  V(DatePrototypeGetFullYear)                  \
  V(DatePrototypeGetHours)                     \
  V(DatePrototypeGetMinutes)                   \
  V(DatePrototypeGetMonth)                     \
  V(DatePrototypeGetSeconds)                   \
  V(DatePrototypeGetTime)                      \
  V(FunctionPrototypeHasInstance)              \
  V(GlobalIsFinite)                            \
  V(GlobalIsNaN)                               \
  V(MapPrototypeEntries)                       \
  V(MapPrototypeGetSize)                       \
  V(MapPrototypeHas)                           \
  V(MapPrototypeKeys)                          \
  V(MapPrototypeValues)                        \
  V(MathAbs)                                   \
  V(MathCeil)                                  \
  V(MathClz32)                                 \
  V(MathFloor)                                 \
  V(MathFround)                                \
  V(MathImul)                                  \
  V(MathMax)                                   \
  V(MathMin)                                   \
  V(MathRound)                                 \
  V(MathSign)                                  \
  V(MathSqrt)                                  \
  V(MathTrunc)                                 \
  V(NumberIsFinite)                            \
  V(NumberIsInteger)                           \
  V(NumberIsNaN)                               \
  V(NumberIsSafeInteger)                       \
  V(ObjectIs)                                  \
  V(ObjectPrototypeIsPrototypeOf)              \
  V(PromisePrototypeCatch)                     \
  V(PromisePrototypeThen)                      \
  V(PromiseResolveTrampoline)                  \
  V(RegExpPrototypeExec)                       \
  V(RegExpPrototypeTest)                       \
  V(ReturnReceiver)                            \
  V(SetPrototypeEntries)                       \
  V(SetPrototypeGetSize)                       \
  V(SetPrototypeValues)                        \
  V(StringFromCharCode)                        \
  V(StringPrototypeCharAt)                     \
  V(StringPrototypeCharCodeAt)                 \
  V(StringPrototypeCodePointAt)                \
  V(StringPrototypeSlice)                      \
  V(StringPrototypeSubstr)                     \
  V(StringPrototypeSubstring)                  \
  V(StringPrototypeIndexOf)                    \
  V(StringPrototypeIncludes)                   \
  V(StringPrototypeIterator)                   \
  V(StringPrototypeMatch)                      \
  IEEE_754_UNARY_LIST(V)                       \
  IEEE_754_BINARY_LIST(V)                      \
  IF_INTL(V, StringPrototypeLocaleCompareIntl) \
  IF_INTL(V, StringPrototypeToLowerCaseIntl)   \
  IF_INTL(V, StringPrototypeToUpperCaseIntl)   \
  CONTINUATION_PRESERVED_EMBEDDER_DATA_LIST(V)

#define DECLARE_BUILTIN_REDUCER(Name, ...)                          \
  MaybeReduceResult TryReduce##Name(ValueNode* context,             \
                                    compiler::JSFunctionRef target, \
                                    CallArguments& args);
  MAGLEV_REDUCER_BUILTIN(DECLARE_BUILTIN_REDUCER)
#undef DECLARE_BUILTIN_REDUCER

  // Whether {name} on instances of {regexp_initial_map} is still {original}
  // from RegExp.prototype. Records the dependencies that keep it that way.
  bool IsOriginalRegExpPrototypeMethod(compiler::MapRef regexp_initial_map,
                                       compiler::NameRef name,
                                       compiler::JSFunctionRef original);
  // Returns {regexp}.lastIndex as an Int32 if KNA already knows it holds a
  // non-negative Smi constant, without emitting any loads or deopt checks.
  // Aborts with kUnreachable if the known lastIndex has an empty type.
  MaybeReduceResult TryGetKnownNonNegativeSmiRegExpLastIndex(ValueNode* regexp);
  // Deopts unless {regexp}.lastIndex is a non-negative Smi, which the fast
  // regexp builtins require, and returns it as an Int32.
  ReduceResult BuildCheckRegExpLastIndex(ValueNode* regexp);
  // Returns the RegExpData of {regexp} if it is a regexp literal that nothing
  // has used yet. Such a regexp still has its initial data and a lastIndex of
  // 0, so it execs from index 0 whatever its flags. {uses_last_index} is set
  // to whether exec writes lastIndex, i.e. the literal is global or sticky.
  ValueNode* TryGetFreshRegExpLiteralData(ValueNode* regexp,
                                          bool* uses_last_index);
  // Calls a fast regexp builtin through {call_exec}, unless the quick check of
  // {regexp} shows that it cannot match {subject}; the result is then
  // {no_match_result}. {literal_data} is the result of
  // TryGetFreshRegExpLiteralData for {regexp}. If {known_last_index} is
  // non-null, it is an already-validated non-negative Smi value as Int32.
  // {mode} names the builtin's start index. Beyond the lastIndex reset that
  // the quick check does, a failing call must have no side effects.
  template <typename CallExec>
  ReduceResult BuildRegExpExecUnlessQuickCheckRejects(
      ValueNode* regexp, ValueNode* literal_data, ValueNode* subject,
      RegExpExecQuickCheckRejects::Mode mode, RootIndex no_match_result,
      CallExec&& call_exec, ValueNode* known_last_index = nullptr);
  // Reduces a call to a RegExp.prototype method on a receiver with the initial
  // RegExp map to a fast builtin. {call_builtin} emits that call, given the
  // native context, the regexp and the string argument. {call_data_builtin}
  // does the same for a fresh literal that is neither global nor sticky, with
  // the literal's RegExpData in place of the regexp. Pass {original_exec} for
  // a method that looks up exec, which then must be unmodified.
  template <typename CallBuiltin, typename CallDataBuiltin>
  MaybeReduceResult TryReduceFastRegExpPrototypeMethod(
      compiler::JSFunctionRef target, CallArguments& args,
      std::string_view method_name,
      compiler::OptionalJSFunctionRef original_exec, RootIndex no_match_result,
      CallBuiltin&& call_builtin, CallDataBuiltin&& call_data_builtin);

  MaybeReduceResult TryBuildLoadJSCollectionTable(CallArguments& args,
                                                  InstanceType instance_type);
  MaybeReduceResult TryReduceCollectionIteratorCreation(
      compiler::JSFunctionRef target, CallArguments& args,
      InstanceType instance_type, compiler::MapRef iterator_map);
  MaybeReduceResult TryReduceCollectionPrototypeSize(
      CallArguments& args, InstanceType instance_type);

  MaybeReduceResult TryReducePromiseThenImpl(const char* trace_name,
                                             CallArguments& args,
                                             ValueNode* on_fulfilled,
                                             ValueNode* on_rejected,
                                             bool needs_then_protector);

  // Reduces a TypedArray construct (not call — calling a TypedArray
  // constructor without new throws) to Builtin::kCreateTypedArray.
  MaybeReduceResult TryReduceTypedArrayConstructor(
      ValueNode* context, compiler::JSFunctionRef target, ValueNode* new_target,
      CallArguments& args);

  // Returns kDoneWithoutPayload if checks passed successfully.
  MaybeReduceResult TryReduceDatePrototypeGetFieldPrologue(
      compiler::JSFunctionRef target, CallArguments& args);
  MaybeReduceResult TryReduceDatePrototypeGetField(
      compiler::JSFunctionRef target, CallArguments& args,
      JSDate::FieldIndex field);

  MaybeReduceResult DoTryReduceMathRound(ValueNode* context,
                                         CallArguments& args,
                                         Float64Round::Kind kind);
  template <typename Int32Binop, typename Float64Binop>
  MaybeReduceResult TryReduceMathMinMax(CallArguments& args,
                                        Int32Binop&& int32_case,
                                        Float64Binop&& float64_case);
  ReduceResult BuildFloat64IsNan(ValueNode* value, bool flip);
  ReduceResult BuildFloat64IsFinite(ValueNode* value);
  ReduceResult BuildTaggedNumberPredicate(
      ValueNode* arg, NodeType arg_type, bool smi_result,
      base::FunctionRef<ReduceResult(ValueNode*)> heap_number_predicate);
  MaybeReduceResult TryReduceNumberPredicate(
      CallArguments& args, bool int_result,
      base::FunctionRef<bool(Float64)> fold_constant,
      base::FunctionRef<ReduceResult(ValueNode*)> float64_predicate,
      base::FunctionRef<ReduceResult(ValueNode*)> holey_float64_predicate);
  MaybeReduceResult TryReduceGlobalNumberPredicate(
      CallArguments& args, bool finite_result,
      base::FunctionRef<bool(Float64)> fold_constant,
      base::FunctionRef<ReduceResult(ValueNode*)> float64_predicate);
  MaybeReduceResult TryReduceBuiltin(
      Builtin builtin_id, ValueNode* context, compiler::JSFunctionRef target,
      CallArguments& args, const compiler::FeedbackSource& feedback_source);

  template <typename LoadNode>
  MaybeReduceResult TryBuildLoadDataView(const CallArguments& args,
                                         ExternalArrayType type);
  template <typename StoreNode, typename Function>
  MaybeReduceResult TryBuildStoreDataView(const CallArguments& args,
                                          ExternalArrayType type,
                                          Function&& getValue);
  MaybeReduceResult TryBuildStoreDoubleDataView(const CallArguments& args,
                                                ExternalArrayType type);
  ReduceResult BuildLoadJSDataViewByteLength(ValueNode* js_data_view);
  ReduceResult BuildLoadJSDataViewDataPointer(ValueNode* js_data_view);
  ReduceResult BuildLoadElements(
      ValueNode* object, std::optional<ElementsKind> kind = std::nullopt);

  ReduceResult BuildLoadJSArrayLength(ValueNode* js_array,
                                      NodeType length_type = NodeType::kSmi);

  template <typename ReducerCb>
  MaybeReduceResult TryWithFastArrayElements(const char* builtin_name,
                                             CallArguments& args,
                                             ReducerCb Reducer);

  template <typename ReducerCb>
  MaybeReduceResult TryWithArrayIterationArgs(const char* builtin_name,
                                              CallArguments& args,
                                              ReducerCb Reducer);

  ReduceResult BuildAssumeMapForElements(ValueNode* elements,
                                         ElementsKind kind);

  // Both inputs must already be strings.
  MaybeReduceResult TryFoldStringConcat(ValueNode* left, ValueNode* right);
  MaybeReduceResult TryReduceStringLength(ValueNode* string);
  MaybeReduceResult TryReduceConstantStringAt(ValueNode* receiver,
                                              ValueNode* index,
                                              StringAtOOBMode oob_mode);
  MaybeReduceResult GetConstantSingleCharacterStringFromCode(uint16_t code);
  ReduceResult BuildLoadStringLength(ValueNode* string);
  ReduceResult BuildStringSubstring(ValueNode* string, ValueNode* from,
                                    ValueNode* to);
  ReduceResult BuildGetCharCodeAt(ValueNode* string, ValueNode* index);
  MaybeReduceResult TryReduceStringPrototypeIndexOfIncludes(CallArguments& args,
                                                            bool is_includes);

  MaybeReduceResult BuildSpeculativeCheckInstanceType(ValueNode* object,
                                                      NodeType target_type,
                                                      InstanceType first,
                                                      InstanceType last);
  ReduceResult BuildCheckInstanceType(ValueNode* object, NodeType target_type,
                                      InstanceType first, InstanceType last);
  ReduceResult GetInt32ElementIndex(ValueNode* index_object);
  MaybeReduceResult TryReuseKnownPropertyLoad(ValueNode* lookup_start_object,
                                              compiler::NameRef name);
  void RecordKnownProperty(ValueNode* lookup_start_object, PropertyKey key,
                           ValueNode* value, PropertyConstness constness,
                           compiler::AccessMode access_mode);
  ValueNode* GetValueOrUndefined(ValueNode* maybe_value) {
    if (maybe_value == nullptr) {
      return GetRootConstant(RootIndex::kUndefinedValue);
    }
    return maybe_value;
  }

  // Optional integer positions treat an omitted or known undefined value as 0.
  ValueNode* GetValueOrZeroIfUndefined(ValueNode* maybe_value) {
    ValueNode* value = GetValueOrUndefined(maybe_value);
    return value->IsUndefinedValue() ? GetInt32Constant(0) : value;
  }

  ReduceResult BuildInt32Max(ValueNode* a, ValueNode* b);
  ReduceResult BuildInt32Min(ValueNode* a, ValueNode* b);
  ReduceResult BuildInt32Sign(ValueNode* value);
  ReduceResult BuildFloat64Sign(ValueNode* value);

  class BranchBuilder : public BranchBuilderBase<BranchBuilder> {
   public:
    using Label = typename Subgraph<BaseT>::Label;

    BranchBuilder(Subgraph<BaseT>* sub, Label* else_label)
        : BranchBuilderBase<BranchBuilder>(BranchType::kBranchIfFalse),
          sub_(sub),
          else_label_(else_label) {}

    BranchResult FromBool(bool value) const {
      return this->ShouldJump(value) ? BranchResult::kAlwaysFalse
                                     : BranchResult::kAlwaysTrue;
    }

    BranchResult BuildAbort(AbortReason reason) const {
      CHECK(sub_->BuildAbort(reason).IsDoneWithAbort());
      return this->Abort();
    }

    template <typename ControlNodeT, typename... Args>
    BranchResult Build(std::initializer_list<ValueNode*> inputs,
                       Args&&... args);

    void SetBranchSpecializationMode(BranchSpecializationMode) {}
    class PatchAccumulatorInBranchScope {
     public:
      PatchAccumulatorInBranchScope(BranchBuilder&, ValueNode*, RootIndex) {}
    };

   private:
    Subgraph<BaseT>* sub_;
    Label* else_label_;
  };

  BranchResult BuildBranchIfInt32Compare(BranchBuilder& b, Operation op,
                                         ValueNode* lhs, ValueNode* rhs);
  BranchResult BuildBranchIfUint32Compare(BranchBuilder& b, Operation op,
                                          ValueNode* lhs, ValueNode* rhs);

  template <typename BranchBuilderT>
  BranchResult BuildBranchIfInt32ToBooleanTrue(BranchBuilderT& b,
                                               ValueNode* node);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfIntPtrToBooleanTrue(BranchBuilderT& b,
                                                ValueNode* node);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfFloat64ToBooleanTrue(BranchBuilderT& b,
                                                 ValueNode* node);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfHoleyFloat64ToBooleanTrue(BranchBuilderT& b,
                                                      ValueNode* node);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfFloat64IsHole(BranchBuilderT& b, ValueNode* node);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfFloat64IsUndefinedOrHole(BranchBuilderT& b,
                                                     ValueNode* node);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfReferenceEqual(BranchBuilderT& b, ValueNode* lhs,
                                           ValueNode* rhs);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfJSReceiver(BranchBuilderT& b, ValueNode* value);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfUndefined(BranchBuilderT& b, ValueNode* node);
  template <typename BranchBuilderT>
  BranchResult BuildBranchIfUndefinedOrNull(BranchBuilderT& b, ValueNode* node);

  // TODO(victorgomes): Support DoneWithoutValue.
  template <typename CondFn>
  ReduceResult Select(CondFn cond, base::FunctionRef<ReduceResult()> if_true,
                      base::FunctionRef<ReduceResult()> if_false);

  // Like Select, but returns the result as an Int32.
  template <typename CondFn>
  ReduceResult SelectInt32(CondFn cond,
                           base::FunctionRef<ReduceResult()> if_true,
                           base::FunctionRef<ReduceResult()> if_false);

  struct PendingSplice {
    BasicBlock* entry;
    BasicBlock* exit;
    ZoneVector<BasicBlock*> all_blocks;
    KnownNodeAspects::Ptr pre_splice_kna;
  };
  void RecordPendingSplice(BasicBlock* entry, BasicBlock* exit,
                           ZoneVector<BasicBlock*> all_blocks,
                           KnownNodeAspects::Ptr pre_splice_kna) {
    DCHECK(!pending_splice_.has_value());
    DCHECK_NOT_NULL(pre_splice_kna);
    pending_splice_.emplace(PendingSplice{entry, exit, std::move(all_blocks),
                                          std::move(pre_splice_kna)});
  }
  bool HasPendingSplice() const { return pending_splice_.has_value(); }
  const PendingSplice& pending_splice() const {
    DCHECK(pending_splice_.has_value());
    return *pending_splice_;
  }
  // Consumes the pending splice and restores the stashed pre-splice KNA.
  PendingSplice TakePendingSplice() {
    DCHECK(pending_splice_.has_value());
    PendingSplice splice = std::move(*pending_splice_);
    pending_splice_.reset();
    DCHECK_NOT_NULL(splice.pre_splice_kna);
    set_known_node_aspects(std::move(splice.pre_splice_kna));
    return splice;
  }
  void FlushNodesToBlock();

  ZoneVector<std::pair<int, Node*>>& new_nodes_at() { return new_nodes_at_; }
  ZoneVector<Node*>& new_nodes_at_end() { return new_nodes_at_end_; }

  void SetNewNodePosition(BasicBlockPosition position) {
    current_block_position_ = position;
  }

  BasicBlockPosition current_block_position() const {
    return current_block_position_;
  }

  template <UseReprHintRecording hint = UseReprHintRecording::kRecord>
  ReduceResult ConvertInputTo(ValueNode* input, ValueRepresentation expected);

#ifdef DEBUG
  // TODO(victorgomes): Investigate if we can create a better API for this!
  void StartNewPeriod() { new_nodes_current_period_.clear(); }
  bool WasNodeCreatedDuringCurrentPeriod(ValueNode* node) const {
    return new_nodes_current_period_.count(node) > 0;
  }

  Node* GetLastNewNodeInCurrentBlockPosition() {
    if (current_block_position_.is_at_end()) {
      DCHECK(!new_nodes_at_end_.empty());
      return new_nodes_at_end_.back();
    }
    auto pos_cmp = [](const auto& p1, const auto& p2) {
      return p1.first < p2.first;
    };
    std::stable_sort(new_nodes_at_.begin(), new_nodes_at_.end(), pos_cmp);
    auto it_upper = std::upper_bound(
        new_nodes_at_.begin(), new_nodes_at_.end(),
        std::make_pair(current_block_position_.index(), nullptr), pos_cmp);
    DCHECK_NE(it_upper, new_nodes_at_.begin());
    return std::prev(it_upper)->second;
  }
#endif  // DEBUG

  // Tracks whether any node that can throw was emitted since the last
  // ResetPeriodThrowingNode(). Used by the optimizer to decide whether a
  // reduced node's exception handler is still reachable: a reduction can lower
  // a throwing node into several nodes where an intermediate throws but the
  // returned value does not.
  void ResetPeriodThrowingNode() { period_added_throwing_node_ = false; }
  bool period_added_throwing_node() const {
    return period_added_throwing_node_;
  }

  void PushInlineCandidate(MaglevCallSiteInfo* call_site) {
    graph()->inlineable_calls().push(call_site);
  }

  SmiConstant* GetSmiConstant(int constant) const {
    return graph()->GetSmiConstant(constant);
  }
  TaggedIndexConstant* GetTaggedIndexConstant(int constant) {
    return graph()->GetTaggedIndexConstant(constant);
  }
  Int32Constant* GetInt32Constant(int32_t constant) {
    return graph()->GetInt32Constant(constant);
  }
  IntPtrConstant* GetIntPtrConstant(intptr_t constant) {
    return graph()->GetIntPtrConstant(constant);
  }
  Uint32Constant* GetUint32Constant(int constant) {
    return graph()->GetUint32Constant(constant);
  }
  Float64Constant* GetFloat64Constant(double constant) {
    return graph()->GetFloat64Constant(constant);
  }
  Float64Constant* GetFloat64Constant(Float64 constant) {
    return graph()->GetFloat64Constant(constant);
  }
  HoleyFloat64Constant* GetHoleyFloat64Constant(Float64 constant) {
    return graph()->GetHoleyFloat64Constant(constant);
  }
  RootConstant* GetRootConstant(RootIndex index) {
    return graph()->GetRootConstant(index);
  }
  RootConstant* GetBooleanConstant(bool value) {
    return graph()->GetBooleanConstant(value);
  }
  ValueNode* GetConstant(compiler::ObjectRef ref) {
    return graph()->GetConstant(ref);
  }
  ValueNode* GetTrustedConstant(compiler::HeapObjectRef ref,
                                TrustedPointerTag tag) {
    return graph()->GetTrustedConstant(ref, tag);
  }

  ValueNode* GetNumberConstant(double constant);

  bool IsTdzHoleConstant(ValueNode* node);
  ReduceResult GetConvertReceiver(compiler::SharedFunctionInfoRef shared,
                                  ValueNode* receiver,
                                  ConvertReceiverMode mode);
  bool CanInlineCall(const MaglevCompilationUnit* current_unit,
                     compiler::SharedFunctionInfoRef shared,
                     compiler::FeedbackCellRef feedback_cell,
                     float call_frequency, base::Vector<ValueNode*> arguments,
                     UseRepresentationSet use_repr_hints);

  ReduceResult BuildCheckedSmiSizedInt32(ValueNode* input);

  template <Operation kOperation>
  MaybeReduceResult TryFoldInt32UnaryOperation(ValueNode* value);
  template <Operation kOperation>
  MaybeReduceResult TryFoldInt32BinaryOperation(ValueNode* left,
                                                ValueNode* right);
  template <Operation kOperation>
  MaybeReduceResult TryFoldInt32BinaryOperation(ValueNode* left,
                                                int32_t cst_right);
  template <Operation kOperation>
  MaybeReduceResult TryFoldInt32BinaryOperation(int32_t left, int32_t right);

  std::optional<bool> TryFoldInt32CompareOperation(Operation op,
                                                   ValueNode* left,
                                                   ValueNode* right);
  std::optional<bool> TryFoldInt32CompareOperation(Operation op,
                                                   ValueNode* left,
                                                   int32_t cst_right);
  bool TryFoldInt32CompareOperation(Operation op, int32_t left, int32_t right);

  std::optional<bool> TryFoldInt32Condition(AssertCondition condition,
                                            ValueNode* left, ValueNode* right);

  std::optional<bool> TryFoldUint32CompareOperation(Operation op,
                                                    ValueNode* left,
                                                    ValueNode* right);
  bool TryFoldUint32CompareOperation(Operation op, uint32_t left,
                                     uint32_t right);

  std::optional<bool> TryFoldFloat64CompareOperation(Operation op,
                                                     ValueNode* left,
                                                     ValueNode* right);
  std::optional<bool> TryFoldFloat64CompareOperation(Operation op,
                                                     ValueNode* left,
                                                     double cst_right);
  bool TryFoldFloat64CompareOperation(Operation op, double left, double right);

  std::optional<bool> TryFoldReferenceEqual(ValueNode* lhs,
                                            RootIndex rhs_index);
  std::optional<bool> TryFoldReferenceEqual(ValueNode* lhs, ValueNode* rhs);

  template <Operation kOperation>
  MaybeReduceResult TryFoldFloat64UnaryOperationForToNumber(
      NodeType assumed_input_type, ValueNode* value);
  template <Operation kOperation>
  MaybeReduceResult TryFoldFloat64BinaryOperationForToNumber(
      NodeType assumed_input_type, ValueNode* left, ValueNode* right);
  template <Operation kOperation>
  MaybeReduceResult TryFoldFloat64BinaryOperationForToNumber(
      NodeType assumed_input_type, ValueNode* left, double cst_right);

  MaybeReduceResult TryFoldInt32Min(ValueNode* left, ValueNode* right);
  MaybeReduceResult TryFoldInt32Max(ValueNode* left, ValueNode* right);
  MaybeReduceResult TryFoldFloat64Min(ValueNode* left, ValueNode* right);
  MaybeReduceResult TryFoldFloat64Max(ValueNode* left, ValueNode* right);

  MaybeReduceResult TryFoldFloat64RoundToFloat32(ValueNode* input);
  MaybeReduceResult TryFoldFloat64Ieee754Unary(
      Float64Ieee754Unary::Ieee754Function ieee_function, ValueNode* input);
  MaybeReduceResult TryFoldFloat64Ieee754Binary(
      Float64Ieee754Binary::Ieee754Function ieee_function, ValueNode* left,
      ValueNode* right);
  MaybeReduceResult TryFoldInt32CountLeadingZeros(ValueNode* input);
  MaybeReduceResult TryFoldFloat64CountLeadingZeros(ValueNode* input);

  MaybeReduceResult TryFoldLogicalNot(ValueNode* input);

  MaybeReduceResult TryFoldTestTypeOf(
      ValueNode* input, interpreter::TestTypeOfFlags::LiteralFlag literal);

  CheckTypeResult CheckType(ValueNode* node, NodeType type,
                            NodeType* old = nullptr) {
    return known_node_aspects().CheckType(broker(), node, type, old);
  }
  V8_NODISCARD NodeType CheckTypes(ValueNode* node,
                                   std::initializer_list<NodeType> types) {
    return known_node_aspects().CheckTypes(broker(), node, types);
  }

  // Record type information for `node`. The caller needs to insert the
  // corresponding Check node after this, if needed. If the resulting
  // type is empty (i.e., it's impossible that `node` has the wanted type),
  // insert an unconditional deopt.
  MaybeReduceResult EnsureType(ValueNode* node, NodeType type,
                               DeoptimizeReason reason,
                               NodeType* old_type = nullptr) {
    EnsureTypeResult ensure_res =
        known_node_aspects().EnsureType(broker(), node, type, old_type);
    if (ensure_res == EnsureTypeResult::kAlreadyHadType) {
      return node;
    }
    if (ensure_res == EnsureTypeResult::kContradiction) {
      return EmitUnconditionalDeopt(reason);
    }
    return {};
  }

  // Record type information for `node`, when we already know it must have the
  // given type. When the resulting type is empty (i.e., it's impossible that
  // `node` has the wanted type), insert an Abort.
  ReduceResult RecordType(ValueNode* node, NodeType type,
                          NodeType* old = nullptr) {
    DCHECK(!node->Is<VirtualObject>());

    EnsureTypeResult ensure_res =
        known_node_aspects().EnsureType(broker(), node, type, old);
    if (ensure_res == EnsureTypeResult::kContradiction) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    // For Turbolev, we insert an AssumeType node when recording a previously
    // not-known type so that the GraphOptimizer (and in particular the KNA
    // processor) can also be aware of this type when non-eagerly reoptimizing
    // the graph later.
    if (ensure_res == EnsureTypeResult::kAlreadyHadType || !is_turbolev()) {
      return ReduceResult::Done();
    }

    auto* assume_node = NodeBase::New<AssumeType>(zone(), 1, type);
    assume_node->set_input(0, node);
    AttachExtraInfoAndAddToGraph(assume_node);
    return ReduceResult::Done();
  }

  void RecordTypeNoAbort(ValueNode* node, NodeType type,
                         NodeType* old = nullptr) {
    ReduceResult result = RecordType(node, type, old);
    CHECK(result.IsDoneWithoutAbort());
  }

  // Records `type` and an optional stable JSReceiver map on `value` (emitting
  // AssumeType/AssumeMap for Turbolev), or aborts on a contradiction.
  ReduceResult RecordTypeAndStableMap(
      ValueNode* value, NodeType type,
      compiler::OptionalMapRef stable_field_map);

  bool IsEmptyNodeType(NodeType type) {
    return v8::internal::maglev::IsEmptyNodeType(type);
  }
  bool IsEmptyNodeType(ValueNode* node) {
    return known_node_aspects().IsEmptyNodeType(broker(), node);
  }
  NodeType GetType(ValueNode* node) {
    NodeType type = known_node_aspects().GetTypeUnchecked(broker(), node);
    if (v8_flags.maglev_assert_types && type != NodeType::kUnknown)
        [[unlikely]] {
      if (type == NodeType::kNone) {
        // We're generating code which should never be executed.
        ReduceResult result = AddNewNode<Trap>({});
        CHECK(result.IsDoneWithPayload());
      } else {
        // TODO(marja): Consider adding different CheckMaglevType variants
        // based on node->value_representation(). Then we wouldn't need to
        // convert the value to tagged.
        ReduceResult result = AddNewNode<CheckMaglevType>({node}, type);
        CHECK(result.IsDoneWithPayload());
      }
    }
    return type;
  }
  NodeInfo* GetOrCreateInfoFor(ValueNode* node) {
    return known_node_aspects().GetOrCreateInfoFor(broker(), node);
  }
  // Returns true if we statically know that {lhs} and {rhs} have disjoint
  // types.
  bool HaveDisjointTypes(ValueNode* lhs, ValueNode* rhs) {
    NodeType rhs_type = GetType(rhs);
    return HasDisjointType(lhs, rhs_type);
  }

  bool HasDisjointType(ValueNode* lhs, NodeType rhs_type) {
    NodeType lhs_type = GetType(lhs);
    return IsEmptyNodeType(IntersectType(lhs_type, rhs_type));
  }

  void SetKnownValue(ValueNode* node, compiler::ObjectRef constant,
                     std::optional<NodeType> new_node_type = std::nullopt);

  Zone* zone() const { return zone_; }
  Graph* graph() const { return graph_; }
  compiler::JSHeapBroker* broker() const { return broker_; }
  LocalIsolate* local_isolate() const { return broker()->local_isolate(); }
  bool is_turbolev() const {
    return graph()->compilation_info()->is_turbolev();
  }
  bool CanInlineFloat16() const {
    return is_turbolev() ||
           IsSupported(CpuOperation::kFloat16RawBitsConversion);
  }

  KnownNodeAspects& known_node_aspects() {
    static_assert(ReducerBaseWithKNA<BaseT>);
    return base_->known_node_aspects();
  }
  KnownNodeAspects::Ptr TakeKnownNodeAspects() {
    static_assert(ReducerBaseWithKNASetter<BaseT>);
    return base_->TakeKnownNodeAspects();
  }
  void set_known_node_aspects(KnownNodeAspects::Ptr kna) {
    static_assert(ReducerBaseWithKNASetter<BaseT>);
    base_->set_known_node_aspects(std::move(kna));
  }

  friend class Subgraph<BaseT>;

 protected:
  class LazyDeoptResultLocationScope;

  enum class AddNewNodeMode {
    kBuffered,
    kUnbuffered,  // Only support insertion at block end.
  };

  template <typename NodeT, typename... Args>
  ReduceResult AddNewNodeOrGetEquivalent(
      bool convert_inputs, std::initializer_list<ValueNode*> raw_inputs,
      Args&&... args);

  template <typename NodeT>
  static constexpr UseReprHintRecording ShouldRecordUseReprHint() {
    // We do not record a Tagged use on Return, since they are never on the hot
    // path, and will lead to a maximum of one additional Tagging operation in
    // the worst case. This allows loop accumulator to be untagged even if they
    // are later returned.
    if constexpr (std::is_same_v<NodeT, Return>) {
      return UseReprHintRecording::kDoNotRecord;
    } else {
      return UseReprHintRecording::kRecord;
    }
  }

  // TODO(marja): When we have C++26, `inputs` can be std::span<ValueNode*>,
  // since std::intializer_list can be converted to std::span.
  template <typename NodeT, typename InputsT>
  ReduceResult ConvertNodeInputs(
      InputsT raw_inputs, std::array<ValueNode*, NodeT::kInputCount>& inputs);
  template <typename NodeT, typename InputsT>
  void SetNodeInputsNoConversion(NodeT* node, InputsT inputs);
  template <typename NodeT>
  NodeT* AttachExtraInfoAndAddToGraph(NodeT* node);
  template <typename NodeT>
  void AttachDeoptCheckpoint(NodeT* node);
  template <typename NodeT>
  void AttachEagerDeoptInfo(NodeT* node);
  template <typename NodeT>
  void AttachLazyDeoptInfo(NodeT* node);
  template <typename NodeT>
  void AttachExceptionHandlerInfo(NodeT* node);
  template <typename NodeT>
  void MarkPossibleSideEffect(NodeT* node);
  template <typename NodeT>
  void MarkForInt32Truncation(NodeT* node);
  template <typename NodeT>
  void UpdateRange(NodeT* node);

  std::optional<ValueNode*> TryGetConstantAlternative(ValueNode* node);

  // Converts a VirtualObject slot value to the ValueRepresentation expected by
  // BuildInitializeStore for `desc.type`.
  ReduceResult ConvertForField(ValueNode* value, const vobj::Field& desc);
  ReduceResult BuildInitializeStore(
      vobj::Field desc, Allocation* alloc, ValueNode* value,
      StoreTaggedMode store_mode,
      MaybeAssignedFlag maybe_assigned = kMaybeAssigned);
  ReduceResult BuildInitializeStore_Tagged(vobj::Field desc, Allocation* alloc,
                                           ValueNode* value,
                                           StoreTaggedMode store_mode,
                                           MaybeAssignedFlag maybe_assigned);
  ReduceResult BuildInitializeStore_TrustedPointer(vobj::Field desc,
                                                   Allocation* alloc,
                                                   ValueNode* value);

  template <typename T>
  friend class MapInference;

 private:
  template <UseRepresentation kUseRepr>
  std::optional<Float64> TryGetFloatConstantImpl(ValueNode* value,
                                                 NodeType assumed_input_type);

  template <typename NodeT, typename... Args>
  ReduceResult EmitAbruptBlockEnd(std::initializer_list<ValueNode*> inputs,
                                  Args&&... args);

  // Use TryGetConstant instead.
  compiler::OptionalHeapObjectRef TryGetHeapObjectConstant(
      ValueNode* node, ValueNode** constant_node);
  BaseT* base_;

  Graph* graph_;
  Zone* zone_;
  compiler::JSHeapBroker* broker_;

  MaglevGraphLabeller::Provenance current_provenance_;
  BasicBlock* current_block_ = nullptr;
  BasicBlockPosition current_block_position_ = BasicBlockPosition::End();
  AddNewNodeMode add_new_node_mode_ = AddNewNodeMode::kBuffered;

#ifdef DEBUG
  // This is used for dcheck purposes, it is the set of all nodes created in
  // the current "period". Where period is defined by Base. In the case of the
  // GraphBuilder is all nodes created while visiting a bytecode. In the case
  // of GraphOptimizer is all nodes created while visiting a maglev node.
  ZoneSet<Node*> new_nodes_current_period_;
#endif  // DEBUG

  // New node buffers.
  ZoneVector<std::pair<int, Node*>> new_nodes_at_;
  ZoneVector<Node*> new_nodes_at_end_;

  bool period_added_throwing_node_ = false;

  LazyDeoptFrameScope* current_lazy_deopt_scope_ = nullptr;
  EagerDeoptFrameScope* current_eager_deopt_scope_ = nullptr;
  compiler::FeedbackSource current_speculation_feedback_ = {};
  SpeculationMode current_speculation_mode_ =
      SpeculationMode::kDisallowSpeculation;
  std::optional<PendingSplice> pending_splice_;

  // The innermost optimizer-side Subgraph currently being built, or nullptr.
  // Lets a nested Subgraph splice directly into its enclosing subgraph instead
  // of recording a separate top-level pending splice.
  Subgraph<BaseT>* active_subgraph_ = nullptr;
};

// Returns true iff MaglevReducer::TryReduceBuiltin handles {builtin} (i.e. it
// can also be reduced post-inlining by MaglevGraphOptimizer).
constexpr bool IsReducibleBuiltin(Builtin builtin) {
  switch (builtin) {
#define CASE(Name, ...) case Builtin::k##Name:
    MAGLEV_REDUCER_BUILTIN(CASE)
#undef CASE
    return true;
    default:
      return false;
  }
}

template <typename DerivedT, typename BaseT>
class SubgraphBase {
 public:
  class Variable {
   public:
    explicit Variable(int index) : pseudo_register_(index) {}

   private:
    friend class SubgraphBase;
    friend DerivedT;
    interpreter::Register pseudo_register_;
  };

  class Label;

  class LabelForTrackingInterpreterFrameState {
   public:
    LabelForTrackingInterpreterFrameState(SubgraphBase* sg,
                                          int predecessor_count,
                                          int future_bind_offset)
        : sg_(sg),
          predecessor_count_(predecessor_count),
          future_bind_offset_(future_bind_offset) {}
    LabelForTrackingInterpreterFrameState(SubgraphBase* sg,
                                          int predecessor_count,
                                          std::initializer_list<Variable*> vars,
                                          int future_bind_offset)
        : sg_(sg),
          predecessor_count_(predecessor_count),
          vars_(vars),
          future_bind_offset_(future_bind_offset) {}

   private:
    friend class Label;
    SubgraphBase* sg_;
    int predecessor_count_;
    std::vector<Variable*> vars_;
    int future_bind_offset_;
  };

  class Label {
   public:
    Label(SubgraphBase* sg, int predecessor_count);
    Label(SubgraphBase* sg, int predecessor_count,
          std::initializer_list<Variable*> vars);

    // NOLINTNEXTLINE(runtime/explicit)
    Label(const LabelForTrackingInterpreterFrameState& label);

    Label(const Label&) = delete;
    Label(Label&&) = delete;
    Label& operator=(const Label&) = delete;
    Label& operator=(Label&&) = delete;

    ~Label() {
      // If variable_merge_state_ is non-null, at least one finalized BasicBlock
      // in the graph has a control node whose BasicBlockRef is linked into
      // `ref_` (in kRefList state) waiting for Bind() to resolve it to a target
      // BasicBlock*. Destroying an unbound Label with live predecessors would
      // leave dangling BasicBlockRef* pointers in the graph.
      CHECK_NULL(variable_merge_state_);
      DCHECK_NULL(merge_state_);
    }

    BasicBlockRef* ref() { return &ref_; }
    int predecessor_count() const { return predecessor_count_; }
    bool ShouldTrackInterpreterFrameState() const {
      return future_bind_offset_.has_value();
    }

   private:
    friend class SubgraphBase;
    friend DerivedT;

    int predecessor_count_ = -1;

    // These are for tracking the values of Variables and merging them into
    // variable_frame_.
    MergePointInterpreterFrameState* variable_merge_state_ = nullptr;
    compiler::BytecodeLivenessState* variable_liveness_ = nullptr;
    BasicBlockRef ref_;

    // Used only by MaglevSubGraphBuilder when the label is bound at a
    // future bytecode offset; the optimizer never sets either of these.
    // These are for tracking the values of registers and merging into the
    // interpreter frame. Setting the future_bind_offset to the bytecode offset
    // where the "bind" for this label will be enables tracking.
    // TODO(marja): Unify merge_state_ and variable_merge_state_ and only
    // have one.
    std::optional<int> future_bind_offset_;
    MergePointInterpreterFrameState* merge_state_ = nullptr;
  };

  void set(Variable& v, ValueNode* value) {
    variable_frame_.set(v.pseudo_register_, value);
  }
  ValueNode* get(const Variable& v) const {
    return variable_frame_.get(v.pseudo_register_);
  }

  void GotoOrTrim(Label* label) {
    if (reducer_->current_block() == nullptr) {
      ReducePredecessorCount(label);
      return;
    }
    static_cast<DerivedT*>(this)->Goto(label);
  }

  // Default upper bound on the number of branches a WithFallback fast path may
  // emit into its fallback label; unused predecessors are trimmed when binding.
  static constexpr int kMaxFallbackPredecessors = 4;

  void ReducePredecessorCount(Label* label, unsigned num = 1);

  V8_NODISCARD ReduceResult TrimPredecessorsAndBind(Label* label);

  // Emits `fast_path_fn(&fallback)`, followed by `fallback_fn()` if `fallback`
  // is reachable, merging `vars` at the join point. Both the `fallback` and
  // join labels are always bound or trimmed even when `fast_path_fn` or
  // `fallback_fn` aborts.
  template <typename FFast, typename FSlow>
  V8_NODISCARD ReduceResult
  WithFallback(std::initializer_list<Variable*> vars, FFast&& fast_path_fn,
               FSlow&& fallback_fn,
               int max_fallback_predecessors = kMaxFallbackPredecessors);

  ReduceResult BuildAbort(AbortReason reason) {
    return reducer_->BuildAbort(reason);
  }

 protected:
  SubgraphBase(MaglevReducer<BaseT>* reducer, MaglevCompilationUnit* dummy_unit)
      : reducer_(reducer),
        dummy_unit_(dummy_unit),
        variable_frame_(*dummy_unit, /*known_node_aspects=*/nullptr) {}

  MaglevReducer<BaseT>* reducer() { return reducer_; }
  MaglevCompilationUnit* dummy_unit() { return dummy_unit_; }
  InterpreterFrameState& variable_frame() { return variable_frame_; }

  // Default CRTP hook; the builder side overrides to also MergeDead its
  // separate interpreter-frame-state tracking. The optimizer never
  // triggers it (its labels always have future_bind_offset_ = nullopt).
  void MergeDeadInterpreterFrameState(Label*, unsigned) { UNREACHABLE(); }

  MaglevReducer<BaseT>* reducer_;
  MaglevCompilationUnit* dummy_unit_;
  InterpreterFrameState variable_frame_;
};

bool IsFloat64OrHeapNumberConstant(ValueNode* node);

bool IsSmallFunction(int bytecode_length, base::Vector<ValueNode*> arguments,
                     UseRepresentationSet use_repr_hints,
                     const CompilationFlags& flags);

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_REDUCER_H_
