// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-ir.h"

#include <cmath>
#include <limits>
#include <optional>
#include <type_traits>

#include "src/api/api.h"
#include "src/base/bounds.h"
#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/builtins/builtins-constructor.h"
#include "src/builtins/builtins-inl.h"
#include "src/codegen/code-factory.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/interface-descriptors.h"
#include "src/codegen/macro-assembler.h"
#include "src/common/globals.h"
#include "src/compiler/compilation-dependencies.h"
#include "src/compiler/fast-api-calls.h"
#include "src/compiler/heap-refs.h"
#include "src/compiler/js-heap-broker.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/execution/isolate-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/local-heap.h"
#include "src/heap/parked-scope.h"
#include "src/interpreter/bytecode-flags-and-tokens.h"
#include "src/maglev/maglev-node-type.h"
#include "src/objects/contexts.h"
#include "src/objects/descriptor-array.h"
#include "src/objects/elements-kind.h"
#include "src/objects/fixed-array.h"
#include "src/objects/instance-type-inl.h"
#include "src/objects/instance-type.h"
#include "src/objects/js-array.h"
#include "src/objects/js-generator.h"
#include "src/objects/map.h"
#include "src/objects/property-cell.h"
#include "src/objects/tagged-field.h"
#include "src/roots/static-roots.h"
#ifdef V8_ENABLE_MAGLEV
#include "src/maglev/maglev-assembler-inl.h"
#include "src/maglev/maglev-assembler.h"
#include "src/maglev/maglev-code-gen-state.h"
#include "src/maglev/maglev-regalloc-data.h"
#endif
#include "src/maglev/maglev-compilation-unit.h"
#include "src/maglev/maglev-graph-builder.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/roots/roots.h"

namespace v8 {
namespace internal {
namespace maglev {

#define __ masm->

const char* OpcodeToString(Opcode opcode) {
#define DEF_NAME(Name) #Name,
  static constexpr const char* const names[] = {NODE_BASE_LIST(DEF_NAME)};
#undef DEF_NAME
  return names[static_cast<int>(opcode)];
}

BasicBlock* Phi::predecessor_at(int i) {
  return merge_state_->predecessor_at(i);
}

namespace {

// Prevent people from accidentally using kScratchRegister here and having
// their code break in arm64.
[[maybe_unused]] struct Do_not_use_kScratchRegister_in_arch_independent_code {
} kScratchRegister;
[[maybe_unused]] struct
    Do_not_use_kScratchDoubleRegister_in_arch_independent_code {
} kScratchDoubleRegister;
static_assert(!std::is_same_v<decltype(kScratchRegister), Register>);
static_assert(
    !std::is_same_v<decltype(kScratchDoubleRegister), DoubleRegister>);

#define ASSERT_IS_CONV(Node) static_assert(Node::kProperties.is_conversion());
CONVERSION_NODE_LIST(ASSERT_IS_CONV)
#undef ASSERT_IS_CONV

}  // namespace

#ifdef DEBUG

void NodeBase::CheckCanOverwriteWith(Opcode new_opcode,
                                     OpProperties new_properties) {
  DCHECK_LE(SizeOfNodeForOpcode(new_opcode), SizeOfNodeForOpcode(opcode()));

  // Memory layout before a Node (cf. NodeBase::Allocate):
  // +---------------------------------------------------+
  // [ ExceptionHandlerInfo (if can_throw)               ]
  // [ RegisterSnapshot     (if needs_register_snapshot) ]
  // [ EagerDeoptInfo       (if has_eager_deopt_info)    ]
  // [ LazyDeoptInfo        (if can_lazy_deopt)          ]
  // [ Inputs                                            ]
  // +---------------------------------------------------+
  // No new prefix section may be added, and if a section shrinks or is removed,
  // no section further from `this` may be retained because its negative offset
  // would shift.

  DCHECK_EQ(IsControlNode(new_opcode), IsControlNode(opcode()));
  DCHECK_EQ(IsValueNode(new_opcode), IsValueNode(opcode()));

  OpProperties old_properties = properties();
  int old_input_count = input_count();
  int new_input_count = StaticInputCountForOpcode(new_opcode);

  DCHECK_IMPLIES(new_properties.can_lazy_deopt(),
                 old_properties.can_lazy_deopt());
  DCHECK_IMPLIES(new_properties.has_eager_deopt_info(),
                 old_properties.has_eager_deopt_info());
  DCHECK_IMPLIES(new_properties.needs_register_snapshot(),
                 old_properties.needs_register_snapshot());
  DCHECK_IMPLIES(new_properties.can_throw(), old_properties.can_throw());

  if (old_input_count != new_input_count) {
    // Allow growing inputs only when all prefix metadata is dropped and the
    // new inputs fit within the originally allocated prefix bytes (e.g.,
    // trading RegisterSnapshot space for a single base-allocation input).
    size_t old_prefix_size = ExceptionHandlerInfoSize(old_properties) +
                             RegisterSnapshotSize(old_properties) +
                             EagerDeoptInfoSize(old_properties) +
                             LazyDeoptInfoSize(old_properties) +
                             old_input_count * sizeof(ValueNode*);
    size_t new_prefix_size = new_input_count * sizeof(ValueNode*);
    DCHECK_LE(new_prefix_size, old_prefix_size);
    DCHECK(!new_properties.can_lazy_deopt());
    DCHECK(!new_properties.has_eager_deopt_info());
    DCHECK(!new_properties.needs_register_snapshot());
    DCHECK(!new_properties.can_throw());
  } else if (old_properties.can_lazy_deopt() !=
             new_properties.can_lazy_deopt()) {
    DCHECK(!new_properties.has_eager_deopt_info());
    DCHECK(!new_properties.needs_register_snapshot());
    DCHECK(!new_properties.can_throw());
  } else if (old_properties.has_eager_deopt_info() !=
             new_properties.has_eager_deopt_info()) {
    DCHECK(!new_properties.needs_register_snapshot());
    DCHECK(!new_properties.can_throw());
  } else if (old_properties.needs_register_snapshot() !=
             new_properties.needs_register_snapshot()) {
    DCHECK(!new_properties.can_throw());
  }
}

#endif  // DEBUG

std::ostream& operator<<(std::ostream& os, UseRepresentation repr) {
  switch (repr) {
    case UseRepresentation::kTagged:
      return os << "Tagged";
    case UseRepresentation::kTaggedForNumberToString:
      return os << "TaggedForNumberToString";
    case UseRepresentation::kInt32:
      return os << "Int32";
    case UseRepresentation::kTruncatedInt32:
      return os << "TruncatedInt32";
    case UseRepresentation::kUint32:
      return os << "Uint32";
    case UseRepresentation::kFloat64:
      return os << "Float64";
    case UseRepresentation::kHoleyFloat64:
      return os << "HoleyFloat64";
    case UseRepresentation::kNonTruncated:
      return os << "NonTruncated";
    case UseRepresentation::kAnyUntagged:
      return os << "AnyUntagged";
  }
  UNREACHABLE();
}

std::ostream& operator<<(std::ostream& os, const StringEqualInputMode mode) {
  switch (mode) {
    case StringEqualInputMode::kOnlyStrings:
      return os << "kOnlyStrings";
    case StringEqualInputMode::kStringsOrOddballs:
      return os << "kStringsOrOddballs";
  }
  UNREACHABLE();
}

bool Phi::is_loop_phi() const { return merge_state()->is_loop(); }

bool Phi::is_unwrappable_single_input() const {
  // Single-input loop phis are either resumable or unreachable loops whose sole
  // input is the backedge (potentially defined inside the loop or
  // self-referential).
  return input_count() == 1 && !is_loop_phi();
}

NodeType Phi::type(compiler::JSHeapBroker* broker) {
  DCHECK(is_tagged());
  if (is_unwrappable_single_input()) {
    return IntersectType(type_, input_node(0)->GetStaticType(broker));
  }
  return type_;
}

namespace {
template <typename UnwrapFunction>
ValueNode* UnwrapSinglePhis(ValueNode* node, UnwrapFunction&& unwrap) {
  ValueNode* prev = nullptr;
  while (prev != node) {
    prev = node;
    node = unwrap(node);
    if (Phi* phi = node->TryCast<Phi>()) {
      if (phi->is_unwrappable_single_input()) {
        // This is a Phi with a single input ==> replacing with the input
        // itself.
        node = phi->input_node(0);
      }
    }
  }
  return node;
}
}  // namespace

ValueNode* ValueNode::UnwrapAliasesSlow() {
  return UnwrapSinglePhis(this, [](ValueNode* node) {
    while (node->Is<Identity>()) node = node->input(0).node();
    return node;
  });
}

ValueNode* ValueNode::UnwrapSlow() {
  return UnwrapSinglePhis(this, [](ValueNode* node) {
    while (node->Is<Identity>() || node->is_conversion()) {
      node = node->input(0).node();
    }
    return node;
  });
}

bool Phi::is_unmerged_loop_phi() const {
  DCHECK(is_loop_phi());
  return merge_state()->is_unmerged_loop();
}

void Phi::RecordUseReprHint(UseRepresentationSet repr_mask,
                            bool force_same_loop) {
  // {force_same_loop} is used when recomputing hints after the initial graph
  // build, as {is_unmerged_loop_phi()} is no longer a reliable indicator of
  // whether a use is inside the same loop.
  if (is_loop_phi() && (is_unmerged_loop_phi() || force_same_loop)) {
    same_loop_use_repr_hints_.Add(repr_mask);
  }

  if (!repr_mask.is_subset_of(use_repr_hints_)) {
    use_repr_hints_.Add(repr_mask);

    // Propagate in inputs, ignoring unbounded loop backedges.
    int bound_inputs = input_count();
    if (merge_state()->is_unmerged_loop()) --bound_inputs;

    for (int i = 0; i < bound_inputs; i++) {
      if (Phi* phi_input = input(i).node()->TryCast<Phi>()) {
        phi_input->RecordUseReprHint(repr_mask);
      }
    }
  }
}

namespace {

// ---
// Print
// ---

bool IsStoreToNonEscapedObject(const NodeBase* node) {
  if (CanBeStoreToNonEscapedObject(node->opcode())) {
    DCHECK_GT(node->input_count(), 0);
    if (const Allocation* alloc =
            node->input(0).node()->template TryCast<Allocation>()) {
      return alloc->HasBeenAnalysed() && alloc->HasBeenElided();
    }
  }
  return false;
}

void PrintInputs(std::ostream& os, const NodeBase* node,
                 bool has_regalloc_data) {
  if (!node->has_inputs()) return;

  os << " [";
  for (int i = 0; i < node->input_count(); i++) {
    if (i != 0) os << ", ";
    GetCurrentGraphLabeller()->PrintInput(os, node->input(i),
                                          has_regalloc_data);
  }
  os << "]";
}

void PrintResult(std::ostream& os, const NodeBase* node,
                 bool has_regalloc_data) {}

void PrintResult(std::ostream& os, const ValueNode* node,
                 bool has_regalloc_data) {
  if (has_regalloc_data) {
    auto node_info = node->regalloc_info();
    os << " → " << node_info->result().operand();
    if (node_info->result().operand().IsAllocated() &&
        node_info->is_spilled() &&
        node_info->spill_slot() != node_info->result().operand()) {
      os << " (spilled: " << node_info->spill_slot() << ")";
    }
    if (node_info->has_valid_live_range()) {
      os << ", live range: [" << node_info->live_range().start << "-"
         << node_info->live_range().end << "]";
    }
  }
  if (const Allocation* alloc = node->TryCast<Allocation>()) {
    if (alloc->forced_escaping()) {
      os << " (forced escaping)";
    }
    if ((alloc->HasBeenAnalysed() && alloc->HasBeenElided()) ||
        !node->is_used()) {
      os << " 🪦";
    }
  } else if (!node->is_used()) {
    if (node->opcode() != Opcode::kArgumentsElements &&
        node->properties().is_required_when_unused()) {
      os << ", unused, but required";
    } else {
      os << " 🪦";
    }
  }
  if (!has_regalloc_data) {
    // Don't print to tagged nodes, nor to nodes that we bypass the flag.
    if (!node->is_tagged() && !node->Is<Float64Constant>() &&
        !node->Is<ChangeInt32ToFloat64>()) {
      if (node->can_truncate_to_int32()) {
        os << ", can truncate to int32 " << node->GetStaticRange();
      } else {
        os << ", cannot truncate to int32";
        if (node->is_float64_or_holey_float64()) {
          os << " " << node->GetStaticRange();
        }
      }
    }
  }
}

void PrintTargets(std::ostream& os, const NodeBase* node) {}

void PrintTargets(std::ostream& os, const UnconditionalControlNode* node) {
  os << " b" << node->target()->id();
}

void PrintTargets(std::ostream& os, const BranchControlNode* node) {
  os << " b" << node->if_true()->id() << " b" << node->if_false()->id();
}

void PrintTargets(std::ostream& os, const Switch* node) {
  for (int i = 0; i < node->size(); i++) {
    const BasicBlockRef& target = node->Cast<Switch>()->targets()[i];
    os << " b" << target.block_ptr()->id();
  }
  if (node->Cast<Switch>()->has_fallthrough()) {
    BasicBlock* fallthrough_target = node->Cast<Switch>()->fallthrough();
    os << " b" << fallthrough_target->id();
  }
}

class MaybeUnparkForPrint {
 public:
  MaybeUnparkForPrint() {
    LocalHeap* local_heap = LocalHeap::Current();
    if (local_heap->IsParked()) {
      scope_.emplace(local_heap);
    }
  }

 private:
  std::optional<UnparkedScope> scope_;
};

template <typename NodeT>
void PrintImpl(std::ostream& os, const NodeT* node, bool has_regalloc_data,
               bool skip_targets) {
  MaybeUnparkForPrint unpark;
  os << node->opcode();
  node->PrintParams(os);
  PrintInputs(os, node, has_regalloc_data);
  PrintResult(os, node, has_regalloc_data);
  if (IsStoreToNonEscapedObject(node)) {
    os << " 🪦";
  }
  if (!skip_targets) {
    PrintTargets(os, node);
  }
}

bool RootToBoolean(RootIndex index) {
  switch (index) {
    case RootIndex::kFalseValue:
    case RootIndex::kNullValue:
    case RootIndex::kUndefinedValue:
    case RootIndex::kNanValue:
    case RootIndex::kUndefinedNanValue:
    case RootIndex::kHoleNanValue:
    case RootIndex::kMinusZeroValue:
    case RootIndex::kempty_string:
      return false;
    default:
      return true;
  }
}

#ifdef DEBUG
// For all RO roots, check that RootToBoolean returns the same value as
// BooleanValue on that root.
bool CheckToBooleanOnAllRoots(LocalIsolate* local_isolate) {
  ReadOnlyRoots roots(local_isolate);
  // Use the READ_ONLY_ROOT_LIST macro list rather than a for loop to get nicer
  // error messages if there is a failure.
#define DO_CHECK(type, name, CamelName)                                   \
  /* Ignore 'undefined' roots that are not the undefined value itself. */ \
  /* Also ignore any non-JSAny values. */                                 \
  if ((roots.name() != roots.undefined_value() ||                         \
       RootIndex::k##CamelName == RootIndex::kUndefinedValue) &&          \
      !IsInaccessible(roots.name()) && Is<JSAny>(roots.name())) {         \
    DCHECK_EQ(Object::BooleanValue(roots.name(), local_isolate),          \
              RootToBoolean(RootIndex::k##CamelName));                    \
  }
  READ_ONLY_ROOT_LIST(DO_CHECK)
#undef DO_CHECK
  return true;
}
#endif

}  // namespace

void DeoptInfo::InitializeInputLocations(Zone* zone, size_t count) {
  DCHECK_NULL(input_locations_);
  input_locations_ = zone->AllocateArray<InputLocation>(count);
  // Initialise locations so that they correctly don't have a next use id.
  for (size_t i = 0; i < count; ++i) {
    new (&input_locations_[i]) InputLocation();
  }
  input_location_count_ = count;
}

bool RootConstant::IsAnyHole() const {
  switch (index_) {
#define CASE(Type, Value, CamelName) case RootIndex::k##CamelName:
    HOLE_LIST(CASE)
#undef CASE
    return true;
    default:
      return false;
  }
}

bool RootConstant::ToBoolean(LocalIsolate* local_isolate) const {
#ifdef DEBUG
  // (Ab)use static locals to call CheckToBooleanOnAllRoots once, on first
  // call to this function.
  static bool check_once = CheckToBooleanOnAllRoots(local_isolate);
  DCHECK(check_once);
#endif
  // ToBoolean is only supported for JSAny RO roots.
  DCHECK(RootsTable::IsReadOnly(index_));
  DCHECK(i::Is<JSAny>(*local_isolate->roots_table().handle_at(index_)));
  return RootToBoolean(index_);
}

std::optional<bool> FromConstantToBool(LocalIsolate* local_isolate,
                                       ValueNode* node) {
  DCHECK(IsConstantNode(node->opcode()));
  if (node->IsAnyHoleConstant()) return {};
  switch (node->opcode()) {
#define CASE(Name)                                       \
  case Opcode::k##Name: {                                \
    return node->Cast<Name>()->ToBoolean(local_isolate); \
  }
    CONSTANT_VALUE_NODE_LIST(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}
DeoptInfo::DeoptInfo(Zone* zone, DeoptFrame* top_frame,
                     compiler::FeedbackSource feedback_to_update)
    : top_frame_(top_frame), feedback_to_update_(feedback_to_update) {}

bool LazyDeoptInfo::IsResultRegister(interpreter::Register reg) const {
  if (V8_LIKELY(result_size() == 1)) {
    return reg == result_location_;
  }
  if (result_size() == 0) {
    return false;
  }
  DCHECK_EQ(result_size(), 2);
  return reg == result_location_ ||
         reg == interpreter::Register(result_location_.index() + 1);
}

bool LazyDeoptInfo::InReturnValues(interpreter::Register reg,
                                   interpreter::Register result_location,
                                   int result_size) {
  if (result_size == 0 || !result_location.is_valid()) {
    return false;
  }
  return base::IsInRange(reg.index(), result_location.index(),
                         result_location.index() + result_size - 1);
}

int BuiltinContinuationDeoptFrame::translation_height() const {
  // parameters() in JS Continuation only holds the stack params as the JS
  // trampoline's register ones are appended during translation.
  return parameters().length() +
         (is_javascript() ? JSTrampolineDescriptor::GetRegisterParameterCount()
                          : 0);
}

int InterpretedDeoptFrame::ComputeReturnOffset(
    interpreter::Register result_location, int result_size) const {
  // Return offsets are counted from the end of the translation frame,
  // which is the array [parameters..., locals..., accumulator]. Since
  // it's the end, we don't need to worry about earlier frames.
  if (result_location == interpreter::Register::virtual_accumulator()) {
    return 0;
  } else if (result_location.is_parameter()) {
    // This is slightly tricky to reason about because of zero indexing
    // and fence post errors. As an example, consider a frame with 2
    // locals and 2 parameters, where we want argument index 1 -- looking
    // at the array in reverse order we have:
    //   [acc, r1, r0, a1, a0]
    //                  ^
    // and this calculation gives, correctly:
    //   2 + 2 - 1 = 3
    return unit().register_count() + unit().parameter_count() -
           result_location.ToParameterIndex();
  } else {
    return unit().register_count() - result_location.index();
  }
}

const InterpretedDeoptFrame& LazyDeoptInfo::GetFrameForExceptionHandler(
    const ExceptionHandlerInfo* handler_info) {
  const DeoptFrame* target_frame = &top_frame();
  for (int i = 0;; i++) {
    while (target_frame->type() != DeoptFrame::FrameType::kInterpretedFrame) {
      target_frame = target_frame->parent();
    }
    if (i == handler_info->depth()) break;
    target_frame = target_frame->parent();
  }
  return target_frame->as_interpreted();
}

void NodeBase::Print(std::ostream& os, bool has_regalloc_data,
                     bool skip_targets) const {
  switch (opcode()) {
#define V(Name)         \
  case Opcode::k##Name: \
    return PrintImpl(os, this->Cast<Name>(), has_regalloc_data, skip_targets);
    NODE_BASE_LIST(V)
#undef V
  }
  UNREACHABLE();
}

void NodeBase::Print() const {
  GetCurrentGraphLabeller()->PrintNodeLabel(std::cout, this, false);
  std::cout << " : ";
  Print(std::cout);
  std::cout << std::endl;
}

namespace {
template <typename NodeT>
bool SameOptionsAndInputs(const NodeBase* a, const NodeBase* b) {
  if constexpr (Node::participate_in_cse(NodeBase::opcode_of<NodeT>)) {
    if (a->Cast<NodeT>()->options() != b->Cast<NodeT>()->options()) {
      return false;
    }
    for (int i = 0; i < a->input_count(); ++i) {
      if (a->input_node(i) != b->input_node(i)) return false;
    }
    return true;
  } else {
    return false;
  }
}
}  // namespace

bool NodeBase::IsStructurallyEqualTo(const NodeBase* other) const {
  if (this == other) return true;
  if (opcode() != other->opcode()) return false;
  if (input_count() != other->input_count()) return false;
  switch (opcode()) {
#define V(Name)         \
  case Opcode::k##Name: \
    return SameOptionsAndInputs<Name>(this, other);
    NODE_BASE_LIST(V)
#undef V
  }
  UNREACHABLE();
}

bool ValueNode::MayBeHoleOrUndefinedNan() const {
  DCHECK(is_float64_or_holey_float64());
  switch (opcode()) {
    // Values built out of integers, values that were canonicalized already, and
    // conversions that deopt on the hole and undefined NaNs.
    case Opcode::kChangeInt32ToFloat64:
    case Opcode::kChangeInt32ToHoleyFloat64:
    case Opcode::kChangeIntPtrToFloat64:
    case Opcode::kChangeUint32ToFloat64:
    case Opcode::kChangeUint32ToHoleyFloat64:
    case Opcode::kChangeFloat64ToHoleyFloat64:
    case Opcode::kCheckedHoleyFloat64ToFloat64:
      return false;

    // Both patterns are signalling NaNs, and an IEEE 754 arithmetic
    // instruction never returns one: a NaN operand comes back quieted, and a
    // NaN produced out of non-NaN operands is the default quiet NaN. This says
    // nothing about the operations implemented as a call into C, which can
    // hand back the NaN they were given.
    // Note: Turbolev relies on Turboshaft's MachineOptimizationReducer keeping
    // `signalling_nan_possible = true` so these operations are not folded away
    // after Maglev chose to skip silencing at a FixedDoubleArray sink.
    case Opcode::kFloat64Add:
    case Opcode::kFloat64SpeculateSafeAdd:
    case Opcode::kFloat64Subtract:
    case Opcode::kFloat64Multiply:
    case Opcode::kFloat64Divide:
    case Opcode::kFloat64Sqrt:
      return false;

    case Opcode::kFloat64Constant:
      return Cast<Float64Constant>()->value().is_signalling_nan();
    case Opcode::kHoleyFloat64Constant:
      return Cast<HoleyFloat64Constant>()->value().is_signalling_nan();

    // Casts that reinterpret the bits without touching them, so they carry the
    // patterns exactly when their input does.
    case Opcode::kReturnedValue:
    case Opcode::kUnsafeHoleyFloat64ToFloat64:
    case Opcode::kUnsafeFloat64ToHoleyFloat64:
      return input_node(0)->UnwrapAliases()->MayBeHoleOrUndefinedNan();

    // Reads of memory that anyone can write the patterns into, and operations
    // on the bits rather than on the value: negating 0x7FF7'FFFF'FFF7'FFFF
    // yields the hole, and Float64Max returns its input untouched when both
    // inputs are the same node.
    case Opcode::kLoadFloat64:
    case Opcode::kLoadFixedDoubleArrayElement:
    case Opcode::kLoadHoleyFixedDoubleArrayElement:
    case Opcode::kLoadDoubleDataViewElement:
    case Opcode::kLoadDoubleTypedArrayElement:
    case Opcode::kLoadDoubleConstantTypedArrayElement:
    case Opcode::kCheckedNumberToFloat64:
    case Opcode::kCheckedNumberOrOddballToFloat64:
    case Opcode::kCheckedNumberOrOddballToHoleyFloat64:
    case Opcode::kUnsafeNumberToFloat64:
    case Opcode::kUnsafeNumberOrOddballToFloat64:
    case Opcode::kUnsafeNumberOrOddballToHoleyFloat64:
    case Opcode::kFloat64Abs:
    case Opcode::kFloat64Negate:
    case Opcode::kFloat64Max:
    case Opcode::kFloat64Min:
    case Opcode::kFloat64Round:
    case Opcode::kFloat64RoundToFloat32:
    case Opcode::kFloat64Modulus:
    case Opcode::kFloat64Exponentiate:
    case Opcode::kFloat64Ieee754Unary:
    case Opcode::kFloat64Ieee754Binary:
    // TODO(victorgomes): Look through the inputs instead.
    case Opcode::kPhi:
      return true;

    default:
      // Every node that can produce a Float64 or HoleyFloat64 value has to be
      // classified above.
      UNREACHABLE();
  }
}

void ValueNode::SetHint(compiler::InstructionOperand hint) {
  DCHECK_EQ(state_, kRegallocInfo);
  auto node_info = regalloc_info();
  if (node_info->has_hint()) return;
  node_info->set_hint(hint);
  auto result = node_info->result().operand();
  if (node_info->result().operand().IsUnallocated()) {
    auto operand = compiler::UnallocatedOperand::cast(result);
    if (operand.HasSameAsInputPolicy()) {
      input(operand.input_index()).node()->SetHint(hint);
    }
  }
  if (this->Is<Phi>()) {
    Phi* phi = Cast<Phi>();
    for (int i = 0; i < input_count(); i++) {
      if (phi->is_loop_phi() && phi->is_backedge_offset(i)) {
        continue;
      }
      input(i).node()->SetHint(hint);
    }
  }
}

compiler::OptionalHeapObjectRef ValueNode::TryGetConstant(
    compiler::JSHeapBroker* broker) {
  if (HeapConstant* c = TryCast<HeapConstant>()) {
    return c->object();
  }
  if (RootConstant* c = TryCast<RootConstant>()) {
    return MakeRef(broker,
                   broker->local_isolate_or_isolate()->root_handle(c->index()))
        .AsHeapObject();
  }
  return {};
}

namespace {

template <typename NodeT>
concept ValueNodeWithTypeNeedsHeapBroker = requires(NodeT* node) {
  node->type(std::declval<compiler::JSHeapBroker*>());
};
template <typename NodeT>
concept ValueNodeWithType = requires(NodeT* node) { node->type(); };
template <typename NodeT>
concept ValueNodeWithRange = requires(NodeT* node) { node->range(); };

template <typename NodeT>
NodeType GetStaticTypeFor(compiler::JSHeapBroker* broker, NodeT* node) {
  if constexpr (ValueNodeWithTypeNeedsHeapBroker<NodeT>) {
    return node->type(broker);
  } else if constexpr (ValueNodeWithType<NodeT>) {
    return node->type();
  }
  return NodeType::kUnknown;
}

template <typename NodeT>
Range GetStaticRangeFor(const NodeT* node) {
  Range range = Range::All();
  if constexpr (ValueNodeWithRange<NodeT>) {
    range = node->range();
  } else if constexpr (NodeT::kProperties.is_conversion()) {
    range = node->input_node(0)->GetStaticRange();
  }
  // Value-preserving conversions and Checked*Float64ToIndex forward input
  // ranges that may exceed the node's representation. Fall back to the full
  // representation range on an empty intersection (unreachable or
  // always-deopting input) because callers such as MaglevReducer::UpdateRange
  // require non-empty ranges.
  if constexpr (NodeT::kProperties.value_representation() ==
                ValueRepresentation::kInt32) {
    Range clamped = Range::Intersect(range, Range::Int32());
    return clamped.is_empty() ? Range::Int32() : clamped;
  } else if constexpr (NodeT::kProperties.value_representation() ==
                       ValueRepresentation::kUint32) {
    Range clamped = Range::Intersect(range, Range::Uint32());
    return clamped.is_empty() ? Range::Uint32() : clamped;
  } else if constexpr (NodeT::kProperties.value_representation() ==
                       ValueRepresentation::kTaggedSigned) {
    Range clamped = Range::Intersect(range, Range::Smi());
    return clamped.is_empty() ? Range::Smi() : clamped;
  } else {
    return range;
  }
}
}  // namespace

NodeType ValueNode::GetStaticType(compiler::JSHeapBroker* broker) {
  ValueRepresentation repr = properties().value_representation();
  switch (repr) {
    case ValueRepresentation::kInt32:
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kHoleyFloat64: {
      NodeType type = NodeType::kNumber;
      if (repr == ValueRepresentation::kHoleyFloat64) {
        if (const HoleyFloat64Constant* cst = TryCast<HoleyFloat64Constant>()) {
          return cst->value().is_undefined_or_hole_nan() ? NodeType::kUndefined
                                                         : NodeType::kNumber;
        }
        type = NodeType::kNumberOrOddball;
      }
      if (is_conversion()) {
        ValueNode* input = input_node(0)->UnwrapAliases();
        if (!input->is_tagged()) {
          return IntersectType(type, input->GetStaticType(broker));
        }
      } else if (IsAlias()) {
        return IntersectType(type, UnwrapAliases()->GetStaticType(broker));
      }
      return type;
    }
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      break;
    case ValueRepresentation::kNone:
      if (opcode() == Opcode::kIdentity) {
        return UnwrapAliases()->GetStaticType(broker);
      }
      [[fallthrough]];
    case ValueRepresentation::kRawPtr:
      UNREACHABLE();
  }
  switch (opcode()) {
#define CASE(Node)      \
  case Opcode::k##Node: \
    return GetStaticTypeFor<Node>(broker, Cast<Node>());
    VALUE_NODE_LIST(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
  UNREACHABLE();
}

Range Int32ShiftRightLogical::range() const {
  if (std::optional<int32_t> shift = TryGetInt32ConstantInput(kRightIndex)) {
    int32_t s = *shift & 0x1f;
    return Range(0, int64_t{UINT32_MAX} >> s);
  }
  return Range::Uint32();
}

Range UnsafeInt32ToUint32::range() const {
  Range r =
      Range::Intersect(input_node(0)->GetStaticRange(), Range(0, INT32_MAX));
  return r.is_empty() ? Range(0, INT32_MAX) : r;
}

Range UnsafeUint32ToInt32::range() const {
  Range r =
      Range::Intersect(input_node(0)->GetStaticRange(), Range(0, INT32_MAX));
  return r.is_empty() ? Range(0, INT32_MAX) : r;
}

Range BitcastInt32ToUint32::range() const {
  Range r = input_node(0)->GetStaticRange();
  return r.IsUint32() ? r : Range::Uint32();
}

Range BitcastUint32ToInt32::range() const {
  Range r = input_node(0)->GetStaticRange();
  return Range(0, INT32_MAX).contains(r) ? r : Range::Int32();
}

Range ValueNode::GetStaticRange() const {
  switch (opcode()) {
#define CASE(Node)      \
  case Opcode::k##Node: \
    return GetStaticRangeFor<Node>(Cast<Node>());
    VALUE_NODE_LIST(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}

Tribool ValueNode::IsHole(RootIndex hole_index) const {
  if (!CanBeHoleValue(hole_index, opcode())) return Tribool::kFalse;
  if (const RootConstant* cst = TryCast<RootConstant>()) {
    return ToTribool(cst->index() == hole_index);
  }
  if (const LoadTaggedField* load = TryCast<LoadTaggedField>()) {
    // There are a few ways that this can load a hole, for instance through a
    // modules variable, or because this is actually a load from a FixedArray
    // (TryBuildLoadFixedArrayElementConstantIndex emits LoadTaggedField instead
    // of LoadFixedArrayElement when the index is known).
    if (load->type() != NodeType::kUnknown) {
      // There is no NodeType that contains the hole, so if this load has a
      // type, it cannot be the hole.
      return Tribool::kFalse;
    }
    return Tribool::kMaybe;
  }
  if (const LoadFixedArrayElement* load = TryCast<LoadFixedArrayElement>()) {
    DCHECK_EQ(hole_index, RootIndex::kTheHoleValue);
    if (load->load_type() != LoadType::kUnknown) {
      return Tribool::kFalse;
    }
    return Tribool::kMaybe;
  }
  if (Is<Identity>()) {
    return UnwrapAliases()->IsHole(hole_index);
  }
  if (const Phi* phi = TryCast<Phi>()) {
    // Holes are tagged and have NodeType::kOtherHeapObject.
    if (!phi->is_tagged() ||
        !NodeTypeCanBe(phi->type(), NodeType::kOtherHeapObject)) {
      return Tribool::kFalse;
    }
  }
  return Tribool::kMaybe;
}

bool ValueNode::IsAnyHoleConstant() const {
  if (const RootConstant* root = UnwrapAliases()->TryCast<RootConstant>()) {
    return root->IsAnyHole();
  }
  return false;
}

ExternalReference Float64Ieee754Unary::ieee_function_ref() const {
  switch (ieee_function_) {
#define CASE(MathName, ExtName, EnumName) \
  case Ieee754Function::k##EnumName:      \
    return ExternalReference::ieee754_##ExtName##_function();
    IEEE_754_UNARY_LIST(CASE)
#undef CASE
  }
  UNREACHABLE();
}

ExternalReference Float64Ieee754Binary::ieee_function_ref() const {
  switch (ieee_function_) {
#define CASE(MathName, ExtName, EnumName) \
  case Ieee754Function::k##EnumName:      \
    return ExternalReference::ieee754_##ExtName##_function();
    IEEE_754_BINARY_LIST(CASE)
#undef CASE
  }
  UNREACHABLE();
}

// ---
// Check input value representation
// ---

ValueRepresentation ToValueRepresentation(MachineType type) {
  switch (type.representation()) {
    case MachineRepresentation::kTagged:
    case MachineRepresentation::kTaggedSigned:
    case MachineRepresentation::kTaggedPointer:
      return ValueRepresentation::kAnyTagged;
    case MachineRepresentation::kFloat64:
      return ValueRepresentation::kFloat64;
    case MachineRepresentation::kWord64:
      DCHECK_EQ(kSystemPointerSize, 8);
      return ValueRepresentation::kIntPtr;
    default:
      return ValueRepresentation::kInt32;
  }
}

void NodeBase::CheckInputIs(int i, ValueRepresentation expected) const {
  const ValueNode* inp = input(i).node()->UnwrapAliases();
  DCHECK(!inp->Is<Identity>());
  ValueRepresentation got = inp->properties().value_representation();
  bool valid = ValueRepresentationIs(got, expected);
  if (!valid) {
    std::ostringstream str;
    str << "Type representation error: node ";
    if (GetCurrentGraphLabeller()) {
      str << "#" << GetCurrentGraphLabeller()->NodeId(this) << " : ";
    }
    str << opcode() << " (input @" << i << " = " << inp->opcode() << ") type "
        << got << " is not " << expected;
    FATAL("%s", str.str().c_str());
  }
}

void NodeBase::CheckInputIs(int i, Opcode expected) const {
  const ValueNode* inp = input(i).node();
  Opcode got = inp->opcode();
  if (got != expected) {
    std::ostringstream str;
    str << "Opcode error: node ";
    if (GetCurrentGraphLabeller()) {
      str << "#" << GetCurrentGraphLabeller()->NodeId(this) << " : ";
    }
    str << opcode() << " (input @" << i << " = " << inp->opcode() << ") opcode "
        << got << " is not " << expected;
    FATAL("%s", str.str().c_str());
  }
}

void GeneratorStore::VerifyInputs() const {
  for (int i = 0; i < input_count(); i++) {
    CheckInputIs(i, ValueRepresentation::kAnyTagged);
  }
}

void Phi::VerifyInputs() const {
  switch (value_representation()) {
#define CASE_REPR(repr)                              \
  case ValueRepresentation::k##repr:                 \
    for (int i = 0; i < input_count(); i++) {        \
      CheckInputIs(i, ValueRepresentation::k##repr); \
    }                                                \
    break;

    CASE_REPR(AnyTagged)
    CASE_REPR(TaggedSigned)
    CASE_REPR(TaggedPointer)
    CASE_REPR(Int32)
    CASE_REPR(Uint32)
    CASE_REPR(Float64)
    CASE_REPR(HoleyFloat64)
#undef CASE_REPR
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
}

#ifdef V8_COMPRESS_POINTERS
void CallWithArrayLike::MarkTaggedInputsAsDecompressing() {
  for (int i = 0; i < input_count(); i++) {
    input(i).node()->SetTaggedResultNeedsDecompress();
  }
}
#endif

void CallBuiltin::VerifyInputs() const {
  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  int count = input_count();
  // Verify context.
  if (descriptor.HasContextParameter()) {
    CheckInputIs(count - 1, ValueRepresentation::kAnyTagged);
    count--;
  }

// {all_input_count} includes the feedback slot and vector.
#ifdef DEBUG
  int all_input_count = count + (has_feedback() ? 2 : 0);
  if (descriptor.AllowVarArgs()) {
    DCHECK_GE(all_input_count, descriptor.GetParameterCount());
  } else {
    DCHECK_EQ(all_input_count, descriptor.GetParameterCount());
  }
#endif
  int i = 0;
  // Check the rest of inputs.
  for (; i < count; ++i) {
    MachineType type = i < descriptor.GetParameterCount()
                           ? descriptor.GetParameterType(i)
                           : MachineType::AnyTagged();
    CheckInputIs(i, ToValueRepresentation(type));
  }
}

#ifdef V8_COMPRESS_POINTERS
void CallBuiltin::MarkTaggedInputsAsDecompressing() {
  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  int count = input_count();
  // Set context.
  if (descriptor.HasContextParameter()) {
    input(count - 1).node()->SetTaggedResultNeedsDecompress();
    count--;
  }
  int i = 0;
  // Set the rest of the tagged inputs.
  for (; i < count; ++i) {
    MachineType type = i < descriptor.GetParameterCount()
                           ? descriptor.GetParameterType(i)
                           : MachineType::AnyTagged();
    if (type.IsTagged() && !type.IsTaggedSigned()) {
      input(i).node()->SetTaggedResultNeedsDecompress();
    }
  }
}
#endif

void StoreTaggedFieldNoWriteBarrier::VerifyInputs() const {
  Base::VerifyInputs();
  // Here we'd like to verify that the write barrier can legitimately be
  // skipped. However, we cannot, since this might be in dead code and our
  // information might be inconsistent. This is because: 1) in Turbolev, we
  // occasionally run the verifier before running GraphOptimizer which would
  // delete dead branches and 2) we generally cannot detect upfront when we're
  // in dead code.

  // TODO(562805652): Could run the check for pure maglev (non-turbolev)
  // compilations without eager inlining, if we were able to have that info
  // here.
}

void CallKnownJSFunction::VerifyInputs() const {
  Base::VerifyInputs();
#if V8_ENABLE_WEBASSEMBLY
  if (can_inline_js_to_wasm_wrapper()) {
    for (int i = kFixedInputCount; i < input_count(); ++i) {
      CheckInputIs(i, Opcode::kProcessWasmArgument);
    }
  }
#else
  DCHECK(!can_inline_js_to_wasm_wrapper());
#endif  // V8_ENABLE_WEBASSEMBLY
}

void UnsafeFloat64ToHoleyFloat64::VerifyInputs() const {
  Base::VerifyInputs();
  CHECK(!input_node(0)->UnwrapAliases()->MayBeHoleOrUndefinedNan());
}

void UnsafeStoreHoleyFloat64::VerifyInputs() const {
  Base::VerifyInputs();
  // This store does not convert hole NaNs to undefined NaNs, so only
  // HoleyFloat64Constant may carry hole/undefined NaNs. A dynamic HoleyFloat64
  // hole means `undefined`, which this raw store would turn into an array hole.
  const ValueNode* value = ValueInput().node()->UnwrapAliases();
  CHECK(value->Is<HoleyFloat64Constant>() || !value->MayBeHoleOrUndefinedNan());
}

StoreMap::StoreMap(uint64_t bitfield, compiler::MapRef map, Kind kind)
    : Base(bitfield | KindField::encode(kind) |
           MapInReadOnlySpaceField::encode(
               HeapLayout::InReadOnlySpace(*map.object()))),
      map_(map) {}

bool StoreMap::NoWriteBarrier() const {
  if (MapInReadOnlySpaceField::decode(bitfield())) return true;
  if (kind() != Kind::kInlinedAllocation) return false;
  const ValueNode* object = ValueInput().node();
  switch (object->opcode()) {
    case Opcode::kAllocation:
      return object->Cast<Allocation>()->allocation_type() ==
             AllocationType::kYoung;
    case Opcode::kFoldedAllocation:
      return object->Cast<FoldedAllocation>()->allocation_type() ==
             AllocationType::kYoung;
    case Opcode::kSubAllocation:
      return object->Cast<SubAllocation>()->allocation_type() ==
             AllocationType::kYoung;
    default:
      UNREACHABLE();
  }
}

// ---
// Reify constants
// ---

DirectHandle<Object> ValueNode::Reify(LocalIsolate* isolate) const {
  switch (opcode()) {
#define V(Name)         \
  case Opcode::k##Name: \
    return this->Cast<Name>()->DoReify(isolate);
    CONSTANT_VALUE_NODE_LIST(V)
#undef V
    default:
      UNREACHABLE();
  }
}

DirectHandle<Object> SmiConstant::DoReify(LocalIsolate* isolate) const {
  return direct_handle(value_, isolate);
}

DirectHandle<Object> TaggedIndexConstant::DoReify(LocalIsolate* isolate) const {
  UNREACHABLE();
}

DirectHandle<Object> Int32Constant::DoReify(LocalIsolate* isolate) const {
  return isolate->factory()->NewNumberFromInt<AllocationType::kOld>(value());
}

DirectHandle<Object> Uint32Constant::DoReify(LocalIsolate* isolate) const {
  return isolate->factory()->NewNumberFromUint<AllocationType::kOld>(value());
}

DirectHandle<Object> IntPtrConstant::DoReify(LocalIsolate* isolate) const {
  return isolate->factory()->NewNumberFromInt64<AllocationType::kOld>(value());
}

DirectHandle<Object> Float64Constant::DoReify(LocalIsolate* isolate) const {
  UNREACHABLE();
}

DirectHandle<Object> HoleyFloat64Constant::DoReify(
    LocalIsolate* isolate) const {
  UNREACHABLE();
}

namespace {

NodeType StaticTypeForConstant(compiler::JSHeapBroker* broker,
                               compiler::HeapObjectRef ref) {
  if (ref.HoleType() != compiler::HoleType::kNone) {
    return NodeType::kOtherHeapObject;
  }
  NodeType type = StaticTypeForMap(ref.map(broker), broker);
  DCHECK(!IsEmptyNodeType(type));
  return type;
}

}  // namespace

HeapConstant::HeapConstant(uint64_t bitfield, compiler::HeapObjectRef object,
                           compiler::JSHeapBroker* broker)
    : HeapConstant(bitfield, object, StaticTypeForConstant(broker, object)) {}

DirectHandle<Object> HeapConstant::DoReify(LocalIsolate* isolate) const {
  return object_.object();
}

DirectHandle<Object> TrustedConstant::DoReify(LocalIsolate* isolate) const {
  return object_.object();
}

NodeType RootConstant::type(compiler::JSHeapBroker* broker) {
  switch (index()) {
    case RootIndex::kTrueValue:
    case RootIndex::kFalseValue:
      return NodeType::kBoolean;
    case RootIndex::kUndefinedValue:
      return NodeType::kUndefined;
    case RootIndex::kNullValue:
      return NodeType::kNull;
    default:
      compiler::HeapObjectRef ref = TryGetConstant(broker).value();
      return StaticTypeForConstant(broker, ref);
  }
}

Handle<Object> RootConstant::DoReify(LocalIsolate* isolate) const {
  return isolate->root_handle(index());
}

#ifdef V8_ENABLE_MAGLEV

bool FromConstantToBool(MaglevAssembler* masm, ValueNode* node) {
  // TODO(leszeks): Getting the main thread local isolate is not what we
  // actually want here, but it's all we have, and it happens to work because
  // really all we're using it for is ReadOnlyRoots. We should change ToBoolean
  // to be able to pass ReadOnlyRoots in directly.
  std::optional<bool> result =
      FromConstantToBool(masm->isolate()->AsLocalIsolate(), node);
  if (!result.has_value()) {
    __ Abort(AbortReason::kUnreachable);
    return false;
  }
  return *result;
}

// ---
// Load node to registers
// ---

namespace {
template <typename NodeT>
void LoadToRegisterHelper(const NodeT* node, MaglevAssembler* masm,
                          Register reg) {
  if constexpr (IsConstantNode(Node::opcode_of<NodeT>) &&
                !IsDoubleRepresentation(
                    NodeT::kProperties.value_representation())) {
    return node->DoLoadToRegister(masm, reg);
  } else {
    UNREACHABLE();
  }
}
template <typename NodeT>
void LoadToRegisterHelper(const NodeT* node, MaglevAssembler* masm,
                          DoubleRegister reg) {
  if constexpr (IsConstantNode(Node::opcode_of<NodeT>) &&
                IsDoubleRepresentation(
                    NodeT::kProperties.value_representation())) {
    return node->DoLoadToRegister(masm, reg);
  } else {
    UNREACHABLE();
  }
}
}  // namespace

void ValueNode::LoadToRegister(MaglevAssembler* masm, Register reg) const {
  switch (opcode()) {
#define V(Name)         \
  case Opcode::k##Name: \
    return LoadToRegisterHelper(this->Cast<Name>(), masm, reg);
    VALUE_NODE_LIST(V)
#undef V
    default:
      UNREACHABLE();
  }
}
void ValueNode::LoadToRegister(MaglevAssembler* masm,
                               DoubleRegister reg) const {
  switch (opcode()) {
#define V(Name)         \
  case Opcode::k##Name: \
    return LoadToRegisterHelper(this->Cast<Name>(), masm, reg);
    VALUE_NODE_LIST(V)
#undef V
    default:
      UNREACHABLE();
  }
}

bool ValueNode::MaterializesToZero() const {
  switch (opcode()) {
    case Opcode::kSmiConstant:
      return Cast<SmiConstant>()->value() == Smi::zero();
    case Opcode::kInt32Constant:
      return Cast<Int32Constant>()->value() == 0;
    case Opcode::kUint32Constant:
      return Cast<Uint32Constant>()->value() == 0;
    case Opcode::kIntPtrConstant:
      return Cast<IntPtrConstant>()->value() == 0;
    default:
      return false;
  }
}

void SmiConstant::DoLoadToRegister(MaglevAssembler* masm, Register reg) const {
  __ Move(reg, value());
}

void TaggedIndexConstant::DoLoadToRegister(MaglevAssembler* masm,
                                           Register reg) const {
  __ Move(reg, value());
}

void Int32Constant::DoLoadToRegister(MaglevAssembler* masm,
                                     Register reg) const {
  __ Move(reg, value());
}

void Uint32Constant::DoLoadToRegister(MaglevAssembler* masm,
                                      Register reg) const {
  __ Move(reg, value());
}

void IntPtrConstant::DoLoadToRegister(MaglevAssembler* masm,
                                      Register reg) const {
  __ Move(reg, value());
}

void Float64Constant::DoLoadToRegister(MaglevAssembler* masm,
                                       DoubleRegister reg) const {
  __ Move(reg, value());
}

void HoleyFloat64Constant::DoLoadToRegister(MaglevAssembler* masm,
                                            DoubleRegister reg) const {
  __ Move(reg, value());
}

void HeapConstant::DoLoadToRegister(MaglevAssembler* masm, Register reg) const {
  if (decompresses_tagged_result()) {
    __ Move(reg, object_.object());
  } else {
    __ MoveTagged(reg, object_.object());
  }
}

void RootConstant::DoLoadToRegister(MaglevAssembler* masm, Register reg) const {
  if (decompresses_tagged_result()) {
    __ LoadRoot(reg, index());
  } else {
    __ LoadTaggedRoot(reg, index());
  }
}

void TrustedConstant::DoLoadToRegister(MaglevAssembler* masm,
                                       Register reg) const {
  __ Move(reg, object_.object());
}

// ---
// Arch agnostic nodes
// ---

#define TURBOLEV_UNREACHABLE_NODE(Name)                               \
  void Name::SetValueLocationConstraints() { UNREACHABLE(); }         \
  void Name::GenerateCode(MaglevAssembler*, const ProcessingState&) { \
    UNREACHABLE();                                                    \
  }

TURBOLEV_VALUE_NODE_LIST(TURBOLEV_UNREACHABLE_NODE)
TURBOLEV_NON_VALUE_NODE_LIST(TURBOLEV_UNREACHABLE_NODE)

TURBOLEV_UNREACHABLE_NODE(AssertRangeInt32)
TURBOLEV_UNREACHABLE_NODE(AssertRangeFloat64)
TURBOLEV_UNREACHABLE_NODE(Int32Modulus)

#undef TURBOLEV_UNREACHABLE_NODE

void SmiConstant::SetValueLocationConstraints() { DefineAsConstant(this); }
void SmiConstant::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {}

void TaggedIndexConstant::SetValueLocationConstraints() {
  DefineAsConstant(this);
}
void TaggedIndexConstant::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {}

void Int32Constant::SetValueLocationConstraints() { DefineAsConstant(this); }
void Int32Constant::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {}

void Uint32Constant::SetValueLocationConstraints() { DefineAsConstant(this); }
void Uint32Constant::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {}

void IntPtrConstant::SetValueLocationConstraints() { DefineAsConstant(this); }
void IntPtrConstant::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {}

void Float64Constant::SetValueLocationConstraints() { DefineAsConstant(this); }
void Float64Constant::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {}

void HoleyFloat64Constant::SetValueLocationConstraints() {
  DefineAsConstant(this);
}
void HoleyFloat64Constant::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {}

void HeapConstant::SetValueLocationConstraints() { DefineAsConstant(this); }
void HeapConstant::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {}

void TrustedConstant::SetValueLocationConstraints() { DefineAsConstant(this); }
void TrustedConstant::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
#ifndef V8_ENABLE_SANDBOX
  UNREACHABLE();
#endif
}

void RootConstant::SetValueLocationConstraints() { DefineAsConstant(this); }
void RootConstant::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {}

void InitialValue::SetValueLocationConstraints() {
  result().SetUnallocated(compiler::UnallocatedOperand::FIXED_SLOT,
                          stack_slot(), kNoVreg);
}
void InitialValue::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  // No-op, the value is already in the appropriate slot.
}

// static
uint32_t InitialValue::stack_slot(uint32_t register_index) {
  // TODO(leszeks): Make this nicer.
  return (StandardFrameConstants::kExpressionsOffset -
          UnoptimizedFrameConstants::kRegisterFileFromFp) /
             kSystemPointerSize +
         register_index;
}

uint32_t InitialValue::stack_slot() const {
  return stack_slot(source_.index());
}

int FunctionEntryStackCheck::MaxCallStackArgs() const { return 0; }
void FunctionEntryStackCheck::SetValueLocationConstraints() {
  set_temporaries_needed(2);
  // kReturnRegister0 should not be one of the available temporary registers.
  RequireSpecificTemporary(kReturnRegister0);
}
void FunctionEntryStackCheck::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  // Stack check. This folds the checks for both the interrupt stack limit
  // check and the real stack limit into one by just checking for the
  // interrupt limit. The interrupt limit is either equal to the real
  // stack limit or tighter. By ensuring we have space until that limit
  // after building the frame we can quickly precheck both at once.
  const int stack_check_offset = masm->code_gen_state()->stack_check_offset();
  // Only NewTarget can be live at this point.
  DCHECK_LE(register_snapshot().live_registers.Count(), 1);
  Builtin builtin =
      register_snapshot().live_tagged_registers.has(
          kJavaScriptCallNewTargetRegister)
          ? Builtin::kMaglevFunctionEntryStackCheck_WithNewTarget
          : Builtin::kMaglevFunctionEntryStackCheck_WithoutNewTarget;
  ZoneLabelRef done(masm);
  Condition cond = __ FunctionEntryStackCheck(stack_check_offset);
  if (masm->isolate()->is_short_builtin_calls_enabled()) {
    __ JumpIf(cond, *done, Label::kNear);
    __ Move(kReturnRegister0, Smi::FromInt(stack_check_offset));
    __ MacroAssembler::CallBuiltin(builtin);
    masm->DefineLazyDeoptPoint(lazy_deopt_info());
  } else {
    __ JumpToDeferredIf(
        NegateCondition(cond),
        [](MaglevAssembler* masm, ZoneLabelRef done,
           FunctionEntryStackCheck* node, Builtin builtin,
           int stack_check_offset) {
          __ Move(kReturnRegister0, Smi::FromInt(stack_check_offset));
          __ MacroAssembler::CallBuiltin(builtin);
          masm->DefineLazyDeoptPoint(node->lazy_deopt_info());
          __ Jump(*done);
        },
        done, this, builtin, stack_check_offset);
  }
  __ bind(*done);
}

void RegisterInput::SetValueLocationConstraints() {
  DefineAsFixed(this, ValueInput());
}
void RegisterInput::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  // Nothing to be done, the value is already in the register.
}

void GetSecondReturnedValue::SetValueLocationConstraints() {
  DefineAsFixed(this, kReturnRegister1);
}
void GetSecondReturnedValue::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  // No-op. This is just a hack that binds kReturnRegister1 to a value node.
  // kReturnRegister1 is guaranteed to be free in the register allocator, since
  // previous node in the basic block is a call.
#ifdef DEBUG
  // Check if the previous node is call.
  Node* previous = nullptr;
  for (Node* node : state.block()->nodes()) {
    if (node == this) {
      break;
    }
    previous = node;
  }
  DCHECK_NE(previous, nullptr);
  DCHECK(previous->properties().is_call());
#endif  // DEBUG
}

void Deopt::SetValueLocationConstraints() {}
void Deopt::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  __ EmitEagerDeopt(this, deoptimize_reason());
}

void Phi::SetValueLocationConstraints() {
  for (Input input : inputs()) {
    UseAny(input);
  }

  // We have to pass a policy for the result, but it is ignored during register
  // allocation. See StraightForwardRegisterAllocator::AllocateRegisters which
  // has special handling for Phis.
  static const compiler::UnallocatedOperand::ExtendedPolicy kIgnoredPolicy =
      compiler::UnallocatedOperand::REGISTER_OR_SLOT_OR_CONSTANT;

  result().SetUnallocated(kIgnoredPolicy, kNoVreg);
}

void Phi::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {}

void ArgumentsElements::SetValueLocationConstraints() {
  using SloppyArgsD =
      CallInterfaceDescriptorFor<Builtin::kNewSloppyArgumentsElements>::type;
  using StrictArgsD =
      CallInterfaceDescriptorFor<Builtin::kNewStrictArgumentsElements>::type;
  using RestArgsD =
      CallInterfaceDescriptorFor<Builtin::kNewRestArgumentsElements>::type;
  static_assert(
      SloppyArgsD::GetRegisterParameter(SloppyArgsD::kArgumentCount) ==
      StrictArgsD::GetRegisterParameter(StrictArgsD::kArgumentCount));
  static_assert(
      SloppyArgsD::GetRegisterParameter(SloppyArgsD::kArgumentCount) ==
      StrictArgsD::GetRegisterParameter(RestArgsD::kArgumentCount));
  UseFixed(ArgumentsCountInput(),
           SloppyArgsD::GetRegisterParameter(SloppyArgsD::kArgumentCount));
  DefineAsFixed(this, kReturnRegister0);
}

void ArgumentsElements::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  Register arguments_count = ToRegister(ArgumentsCountInput().operand());
  switch (create_arguments_type()) {
    case CreateArgumentsType::kMappedArguments:
      __ CallBuiltin<Builtin::kNewSloppyArgumentsElements>(
          __ GetFramePointer(), formal_parameter_count(), arguments_count);
      break;
    case CreateArgumentsType::kUnmappedArguments:
      __ CallBuiltin<Builtin::kNewStrictArgumentsElements>(
          __ GetFramePointer(), formal_parameter_count(), arguments_count);
      break;
    case CreateArgumentsType::kRestParameter:
      __ CallBuiltin<Builtin::kNewRestArgumentsElements>(
          __ GetFramePointer(), formal_parameter_count(), arguments_count);
      break;
  }
}

void AllocateElementsArray::SetValueLocationConstraints() {
  UseAndClobberRegister(LengthInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
  set_double_temporaries_needed(1);
}
void AllocateElementsArray::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Register length = ToRegister(LengthInput());
  Register elements = ToRegister(result());
  Label allocate_elements, done;
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  // Be sure to save the length in the register snapshot.
  RegisterSnapshot snapshot = register_snapshot();
  snapshot.live_registers.set(length);

  // Return empty fixed array if length equal zero.
  __ CompareInt32AndJumpIf(length, 0, kNotEqual, &allocate_elements,
                           Label::Distance::kNear);
  __ LoadRoot(elements, RootIndex::kEmptyFixedArray);
  __ Jump(&done);

  // Allocate a fixed array object.
  __ bind(&allocate_elements);
  __ CompareInt32AndJumpIf(
      length, JSArray::kInitialMaxFastElementArray, kGreaterThanEqual,
      __ GetDeoptLabel(this,
                       DeoptimizeReason::kGreaterThanMaxFastElementArray));
  {
    int element_size_log2;
    RootIndex map_index;
    static constexpr int kDataStartOffset = OFFSET_OF_DATA_START(FixedArray);
    static_assert(kDataStartOffset == OFFSET_OF_DATA_START(FixedDoubleArray));
    if (IsDoubleElementsKind(elements_kind_)) {
      element_size_log2 = kDoubleSizeLog2;
      map_index = RootIndex::kFixedDoubleArrayMap;
    } else {
      element_size_log2 = kTaggedSizeLog2;
      map_index = RootIndex::kFixedArrayMap;
    }

    Register size_in_bytes = scratch;
    __ Move(size_in_bytes, length);
    __ ShiftLeft(size_in_bytes, element_size_log2);
    __ AddInt32(size_in_bytes, kDataStartOffset);
    __ Allocate(snapshot, elements, size_in_bytes, allocation_type());
    __ SetMapAsRoot(elements, map_index);
  }
  {
    static_assert(offsetof(FixedArray, length_) ==
                  offsetof(FixedDoubleArray, length_));
    __ StoreInt32(FieldMemOperand(elements, offsetof(FixedArray, length_)),
                  length);
#if TAGGED_SIZE_8_BYTES
    Register zero = scratch;
    __ Move(zero, 0u);
    __ StoreInt32(
        FieldMemOperand(elements, offsetof(FixedArray, optional_padding_)),
        zero);
#endif  // TAGGED_SIZE_8_BYTES
  }

  // Initialize the array with holes.
  {
    Label loop;
    if (IsDoubleElementsKind(elements_kind_)) {
      MaglevAssembler::TemporaryRegisterScope double_temps(masm);
      DoubleRegister double_hole = double_temps.AcquireDouble();
      __ Move(double_hole, Float64::hole_nan());
      __ bind(&loop);
      __ DecrementInt32(length);
      __ StoreFixedDoubleArrayElement(elements, length, double_hole);
      __ CompareInt32AndJumpIf(length, 0, kGreaterThan, &loop,
                               Label::Distance::kNear);
    } else {
      Register the_hole = scratch;
      __ LoadTaggedRoot(the_hole, RootIndex::kTheHoleValue);
      __ bind(&loop);
      __ DecrementInt32(length);
      // TODO(victorgomes): This can be done more efficiently  by have the root
      // (the_hole) as an immediate in the store.
      __ StoreFixedArrayElementNoWriteBarrier(elements, length, the_hole);
      __ CompareInt32AndJumpIf(length, 0, kGreaterThan, &loop,
                               Label::Distance::kNear);
    }
  }
  __ bind(&done);
}

namespace {

constexpr Builtin BuiltinFor(Operation operation) {
  switch (operation) {
#define BUILTIN_NAME_CASE(name) \
  case Operation::k##name:      \
    return Builtin::k##name##_WithFeedback;
    ARITHMETIC_OPERATION_LIST(BUILTIN_NAME_CASE)
    UNARY_OPERATION_LIST(BUILTIN_NAME_CASE)
#undef BUILTIN_NAME_CASE

#define BUILTIN_WITH_EMBEDDED_FEEDBACK_NAME_CASE(name) \
  case Operation::k##name:                             \
    return Builtin::k##name##_WithEmbeddedFeedback;
    COMPARISON_OPERATION_LIST(BUILTIN_WITH_EMBEDDED_FEEDBACK_NAME_CASE)
#undef BUILTIN_WITH_EMBEDDED_FEEDBACK_NAME_CASE
    default:
      UNREACHABLE();
  }
}

}  // namespace

template <class Derived, Operation kOperation>
void UnaryWithEmbeddedFeedbackNode<Derived,
                                   kOperation>::SetValueLocationConstraints() {
  using D = UnaryOp_WithEmbeddedFeedbackDescriptor;
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  DefineAsFixed(this, kReturnRegister0);
}

template <class Derived, Operation kOperation>
void UnaryWithEmbeddedFeedbackNode<Derived, kOperation>::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  __ CallBuiltin<BuiltinFor(kOperation)>(
      masm->native_context().object(),  // context
      ValueInput(),                     // value
      feedback().offset_,               // feedback offset
      feedback().bytecode_array_        // bytecode array
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

template <class Derived, Operation kOperation>
void BinaryWithEmbeddedFeedbackNode<Derived,
                                    kOperation>::SetValueLocationConstraints() {
  using D = BinaryOp_WithEmbeddedFeedbackDescriptor;
  UseFixed(LeftInput(), D::GetRegisterParameter(D::kLeft));
  UseFixed(RightInput(), D::GetRegisterParameter(D::kRight));
  DefineAsFixed(this, kReturnRegister0);
}

template <class Derived, Operation kOperation>
void BinaryWithEmbeddedFeedbackNode<Derived, kOperation>::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  __ CallBuiltin<BuiltinFor(kOperation)>(
      masm->native_context().object(),  // context
      LeftInput(),                      // left
      RightInput(),                     // right
      feedback().offset_,               // feedback offset
      feedback().bytecode_array_        // bytecode array
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

namespace {
// The BigInt*NoThrow builtins for these operations perform interrupt-checked
// large-number arithmetic and can thus return the TerminationRequested
// sentinel; the others can only signal BigIntTooBig (or never fail).
constexpr bool BigIntBinaryOperationCanTerminate(Operation operation) {
  switch (operation) {
    case Operation::kMultiply:
    case Operation::kDivide:
    case Operation::kModulus:
      return true;
    default:
      return false;
  }
}
}  // namespace

int BigIntBinaryOperation::MaxCallStackArgs() const {
  // All BigInt*NoThrow builtins dispatched in GenerateCode have the same
  // (BigInt, BigInt) signature and thus the same descriptor; Add is a
  // representative.
  using D = CallInterfaceDescriptorFor<Builtin::kBigIntAddNoThrow>::type;
  return D::GetStackParameterCount();
}
void BigIntBinaryOperation::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kBigIntAddNoThrow>::type;
  UseFixed(LeftInput(), D::GetRegisterParameter(0));
  UseFixed(RightInput(), D::GetRegisterParameter(1));
  DefineAsFixed(this, kReturnRegister0);
}
void BigIntBinaryOperation::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  // All these builtins share the same call interface descriptor, so we can
  // select the target at runtime while pinning the inputs once.
  switch (operation()) {
#define CASE(Op, BuiltinName)                                                \
  case Operation::k##Op:                                                     \
    __ CallBuiltin<Builtin::k##BuiltinName>(masm->native_context().object(), \
                                            LeftInput(), RightInput());      \
    break;
    CASE(Add, BigIntAddNoThrow)
    CASE(Subtract, BigIntSubtractNoThrow)
    CASE(Multiply, BigIntMultiplyNoThrow)
    CASE(Divide, BigIntDivideNoThrow)
    CASE(Modulus, BigIntModulusNoThrow)
    CASE(BitwiseAnd, BigIntBitwiseAndNoThrow)
    CASE(BitwiseOr, BigIntBitwiseOrNoThrow)
    CASE(BitwiseXor, BigIntBitwiseXorNoThrow)
    CASE(ShiftLeft, BigIntShiftLeftNoThrow)
    CASE(ShiftRight, BigIntShiftRightNoThrow)
#undef CASE
    default:
      UNREACHABLE();
  }
  // The NoThrow builtins return a Smi sentinel (rather than a BigInt) to signal
  // an exceptional result: Smi 0 for BigIntTooBig or DivisionByZero, and Smi 1
  // for TerminationRequested. In the Smi 0 case we deopt and let the
  // interpreter recompute and raise the right exception.
  Label* deopt = __ GetDeoptLabel(this, DeoptimizeReason::kBigIntTooBig);
  if (BigIntBinaryOperationCanTerminate(operation())) {
    Label done;
    // Not a Smi: this is the BigInt result, nothing to do.
    __ JumpIfNotSmi(kReturnRegister0, &done, Label::kNear);
    // Smi 0 (BigIntTooBig / DivisionByZero): deopt and recompute.
    __ CompareSmiAndJumpIf(kReturnRegister0, Smi::FromInt(1), kNotEqual, deopt);
    // Smi 1 (TerminationRequested): the builtin already observed (and cleared)
    // the terminate interrupt, so deopting would let the interpreter recompute
    // to completion and swallow it. Re-raise the termination in this frame.
    __ Move(kContextRegister, masm->native_context().object());
    __ CallRuntime(Runtime::kTerminateExecution, 0);
    __ DefineLazyDeoptPoint(lazy_deopt_info());
    __ Abort(AbortReason::kUnexpectedReturnFromThrow);
    __ bind(&done);
  } else {
    if (v8_flags.debug_code) {
      Label not_smi;
      __ JumpIfNotSmi(kReturnRegister0, &not_smi, Label::kNear);
      // If this fails, update BigIntBinaryOperationCanTerminate.
      __ CompareSmiAndAssert(kReturnRegister0, Smi::FromInt(1), kNotEqual,
                             AbortReason::kUnexpectedBigIntTerminationSentinel);
      __ bind(&not_smi);
    }
    __ JumpIfSmi(kReturnRegister0, deopt);
  }
}

int BigIntCompare::MaxCallStackArgs() const {
  // The BigInt comparison builtins share the same (BigInt, BigInt) descriptor;
  // Equal is a representative.
  using D = CallInterfaceDescriptorFor<Builtin::kBigIntEqual>::type;
  return D::GetStackParameterCount();
}
void BigIntCompare::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kBigIntEqual>::type;
  UseFixed(LeftInput(), D::GetRegisterParameter(0));
  UseFixed(RightInput(), D::GetRegisterParameter(1));
  DefineAsFixed(this, kReturnRegister0);
}
void BigIntCompare::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  // GreaterThan / GreaterThanOrEqual are lowered by the graph builder to
  // LessThan / LessThanOrEqual with swapped operands.
  switch (operation()) {
    case Operation::kEqual:
      __ CallBuiltin<Builtin::kBigIntEqual>(masm->native_context().object(),
                                            LeftInput(), RightInput());
      break;
    case Operation::kLessThan:
      __ CallBuiltin<Builtin::kBigIntLessThan>(masm->native_context().object(),
                                               LeftInput(), RightInput());
      break;
    case Operation::kLessThanOrEqual:
      __ CallBuiltin<Builtin::kBigIntLessThanOrEqual>(
          masm->native_context().object(), LeftInput(), RightInput());
      break;
    default:
      UNREACHABLE();
  }
}

int BigIntNegate::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kBigIntUnaryMinus>::type;
  return D::GetStackParameterCount();
}
void BigIntNegate::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kBigIntUnaryMinus>::type;
  UseFixed(ValueInput(), D::GetRegisterParameter(0));
  DefineAsFixed(this, kReturnRegister0);
}
void BigIntNegate::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  __ CallBuiltin<Builtin::kBigIntUnaryMinus>(masm->native_context().object(),
                                             ValueInput());
}

#define DEF_OPERATION(Name)                               \
  void Name::SetValueLocationConstraints() {              \
    Base::SetValueLocationConstraints();                  \
  }                                                       \
  void Name::GenerateCode(MaglevAssembler* masm,          \
                          const ProcessingState& state) { \
    Base::GenerateCode(masm, state);                      \
  }
GENERIC_OPERATIONS_NODE_LIST(DEF_OPERATION)
#undef DEF_OPERATION

void ConstantGapMove::SetValueLocationConstraints() { UNREACHABLE(); }

namespace {
template <typename T>
struct GetRegister;
template <>
struct GetRegister<Register> {
  static Register Get(compiler::AllocatedOperand target) {
    return target.GetRegister();
  }
};
template <>
struct GetRegister<DoubleRegister> {
  static DoubleRegister Get(compiler::AllocatedOperand target) {
    return target.GetDoubleRegister();
  }
};
}  // namespace

void ConstantGapMove::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  switch (node_->opcode()) {
#define CASE(Name)                                \
  case Opcode::k##Name:                           \
    return node_->Cast<Name>()->DoLoadToRegister( \
        masm, GetRegister<Name::OutputRegister>::Get(target()));
    CONSTANT_VALUE_NODE_LIST(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}

void GapMove::SetValueLocationConstraints() { UNREACHABLE(); }
void GapMove::GenerateCode(MaglevAssembler* masm,
                           const ProcessingState& state) {
  DCHECK_EQ(source().representation(), target().representation());
  MachineRepresentation repr = source().representation();
  if (source().IsRegister()) {
    Register source_reg = ToRegister(source());
    CHECK(target().IsRegister());
    __ MoveRepr(repr, ToRegister(target()), source_reg);
  } else if (source().IsDoubleRegister()) {
    DoubleRegister source_reg = ToDoubleRegister(source());
    CHECK(target().IsDoubleRegister());
    __ Move(ToDoubleRegister(target()), source_reg);
  } else {
    DCHECK(source().IsAnyStackSlot());
    MemOperand source_op = masm->ToMemOperand(source());
    if (target().IsRegister()) {
      __ MoveRepr(MachineRepresentation::kTaggedPointer, ToRegister(target()),
                  source_op);
    } else if (target().IsDoubleRegister()) {
      __ LoadFloat64(ToDoubleRegister(target()), source_op);
    } else {
      DCHECK(target().IsAnyStackSlot());
      DCHECK_EQ(ElementSizeInBytes(repr), kSystemPointerSize);
      __ MoveRepr(repr, masm->ToMemOperand(target()), source_op);
    }
  }
}

void AssertInt32::SetValueLocationConstraints() {
  UseRegister(LeftInput());
  UseRegister(RightInput());
}
void AssertInt32::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  __ CompareInt32AndAssert(ToRegister(LeftInput()), ToRegister(RightInput()),
                           ToCondition(condition_), reason_);
}

void AssertTaggedSigned::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void AssertTaggedSigned::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  Label ok;
  __ JumpIfSmi(ToRegister(ValueInput()), &ok);
  __ Abort(AbortReason::kOperandIsNotASmi);
  __ bind(&ok);
}

void AssertTaggedPointer::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void AssertTaggedPointer::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Label ok;
  __ JumpIfNotSmi(ToRegister(ValueInput()), &ok);
  __ Abort(AbortReason::kOperandIsASmi);
  __ bind(&ok);
}

void CheckUint32IsSmi::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void CheckUint32IsSmi::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  Register reg = ToRegister(ValueInput());
  // Perform an unsigned comparison against Smi::kMaxValue.
  __ CompareUInt32AndEmitEagerDeoptIf(reg, Smi::kMaxValue, kUnsignedGreaterThan,
                                      DeoptimizeReason::kNotASmi, this);
}

void CheckedSmiUntag::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}

void CheckedSmiUntag::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  // TODO(leszeks): Consider optimizing away this test and using the carry bit
  // of the `sarl` for cases where the deopt uses the value from a different
  // register.
  __ EmitEagerDeoptIfNotSmi(this, value, DeoptimizeReason::kNotASmi);
  __ SmiToInt32(value);
}

void UnsafeSmiUntag::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}

void UnsafeSmiUntag::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  __ AssertSmi(value);
  __ SmiToInt32(value);
}

void CheckInt32IsSmi::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void CheckInt32IsSmi::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  // We shouldn't be emitting this node for 32-bit Smis.
  DCHECK(!SmiValuesAre32Bits());

  // TODO(leszeks): This basically does a SmiTag and throws the result away.
  // Don't throw the result away if we want to actually use it.
  Register reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  __ CheckInt32IsSmi(reg, fail);
}

void CheckIntPtrIsSmi::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void CheckIntPtrIsSmi::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  Register reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  __ CheckIntPtrIsSmi(reg, fail);
}

void CheckedInt32ToUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedInt32ToUint32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  __ CompareInt32AndJumpIf(
      ToRegister(ValueInput()), 0, kLessThan,
      __ GetDeoptLabel(this, DeoptimizeReason::kNotUint32));
}

void CheckedIntPtrToUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
  set_temporaries_needed(1);
}

void CheckedIntPtrToUint32::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  __ Move(scratch, std::numeric_limits<uint32_t>::max());
  __ CompareIntPtrAndJumpIf(
      ToRegister(ValueInput()), scratch, kUnsignedGreaterThan,
      __ GetDeoptLabel(this, DeoptimizeReason::kNotUint32));
}

void UnsafeInt32ToUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnsafeInt32ToUint32::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  DCHECK_EQ(value, ToRegister(result()));
  if (v8_flags.debug_code) {
    __ CompareInt32AndAssert(value, 0, kGreaterThanEqual,
                             AbortReason::kUnexpectedNegativeValue);
  }
  if constexpr (IsZeroExtendedRepresentation(ValueRepresentation::kUint32) !=
                IsZeroExtendedRepresentation(ValueRepresentation::kInt32)) {
    // The int32 input and the uint32 result carry different extensions, so
    // explicitly re-establish the zero extension of the result.
    __ ZeroExtend32To64Bits(value, value);
  }
}

void UnsafeUint32ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnsafeUint32ToInt32::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  DCHECK_EQ(value, ToRegister(result()));
  if (v8_flags.debug_code) {
    __ CompareInt32AndAssert(value, 0, kGreaterThanEqual,
                             AbortReason::kUint32IsNotAInt32);
  }
  if constexpr (IsZeroExtendedRepresentation(ValueRepresentation::kUint32) !=
                IsZeroExtendedRepresentation(ValueRepresentation::kInt32)) {
    // The uint32 input and the int32 result carry different extensions, so
    // explicitly re-establish the sign extension of the result.
    __ SignExtend32To64Bits(value, value);
  }
}

void CheckFloat64IsSmi::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_temporaries_needed(1);
}
void CheckFloat64IsSmi::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  __ TryTruncateDoubleToInt32(scratch, value, fail);
  if (!SmiValuesAre32Bits()) {
    __ CheckInt32IsSmi(scratch, fail, scratch);
  }
}

void CheckHoleyFloat64IsSmi::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_temporaries_needed(1);
}
void CheckHoleyFloat64IsSmi::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  __ TryTruncateDoubleToInt32(scratch, value, fail);
  if (!SmiValuesAre32Bits()) {
    __ CheckInt32IsSmi(scratch, fail, scratch);
  }
}

void CheckedSmiTagInt32::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedSmiTagInt32::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  Register reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  // None of the mutated input registers should be a register input into the
  // eager deopt info.
  DCHECK_REGLIST_EMPTY(RegList{reg} &
                       GetGeneralRegistersUsedAsInputs(eager_deopt_info()));
  __ SmiTagInt32AndJumpIfFail(reg, fail);
}

void CheckedSmiSizedInt32::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedSmiSizedInt32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  // We shouldn't be emitting this node for 32-bit Smis.
  DCHECK(!SmiValuesAre32Bits());

  Register reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  __ CheckInt32IsSmi(reg, fail);
}

void CheckedSmiTagUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedSmiTagUint32::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  // None of the mutated input registers should be a register input into the
  // eager deopt info.
  DCHECK_REGLIST_EMPTY(RegList{reg} &
                       GetGeneralRegistersUsedAsInputs(eager_deopt_info()));
  __ SmiTagUint32AndJumpIfFail(reg, fail);
}

void CheckedSmiTagIntPtr::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedSmiTagIntPtr::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  // None of the mutated input registers should be a register input into the
  // eager deopt info.
  DCHECK_REGLIST_EMPTY(RegList{reg} &
                       GetGeneralRegistersUsedAsInputs(eager_deopt_info()));
  __ SmiTagIntPtrAndJumpIfFail(reg, reg, fail);
}

void UnsafeSmiTagInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnsafeSmiTagInt32::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  __ UncheckedSmiTagInt32(ToRegister(ValueInput()));
}

void UnsafeSmiTagFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
#ifdef DEBUG
  set_temporaries_needed(1);
#endif
}
void UnsafeSmiTagFloat64::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register object = ToRegister(result());

#ifdef DEBUG
  __ AssertFloat64IsSmi(value);
#endif

  __ TruncateDoubleToInt32(object, value);
  __ UncheckedSmiTagInt32(object);
}

void UnsafeSmiTagHoleyFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
#ifdef DEBUG
  set_temporaries_needed(1);
#endif
}
void UnsafeSmiTagHoleyFloat64::GenerateCode(MaglevAssembler* masm,
                                            const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register object = ToRegister(result());

#ifdef DEBUG
  __ AssertHoleyFloat64IsSmi(value);
#endif

  __ TruncateDoubleToInt32(object, value);
  __ UncheckedSmiTagInt32(object);
}

void UnsafeSmiTagUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnsafeSmiTagUint32::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  __ UncheckedSmiTagUint32(ToRegister(ValueInput()));
}

void UnsafeSmiTagIntPtr::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnsafeSmiTagIntPtr::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  // If the IntPtr is guaranteed to be a SMI, we can treat it as Int32.
  // TODO(388844115): Rename IntPtr to make it clear it's non-negative.
  __ UncheckedSmiTagInt32(ToRegister(ValueInput()));
}

void CheckedSmiIncrement::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}

void CheckedSmiIncrement::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Label* deopt_label = __ GetDeoptLabel(this, DeoptimizeReason::kOverflow);
  __ SmiAddConstant(ToRegister(ValueInput()), 1, deopt_label);
}

void CheckedSmiDecrement::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}

void CheckedSmiDecrement::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Label* deopt_label = __ GetDeoptLabel(this, DeoptimizeReason::kOverflow);
  __ SmiSubConstant(ToRegister(ValueInput()), 1, deopt_label);
}

namespace {

void JumpToFailIfNotHeapNumberOrOddball(MaglevAssembler* masm, Register value,
                                        NodeType assumed_input_type,
                                        Label* fail) {
  if (!fail && !v8_flags.debug_code) return;

  static_assert(InstanceType::HEAP_NUMBER_TYPE + 1 ==
                InstanceType::ODDBALL_TYPE);
  if (NodeTypeIs(assumed_input_type, NodeType::kNumber)) {
    // Check if HeapNumber, jump to fail otherwise.
    if (fail) {
      __ JumpIfNotObjectType(value, InstanceType::HEAP_NUMBER_TYPE, fail);
    } else {
      __ AssertObjectType(value, InstanceType::HEAP_NUMBER_TYPE,
                          AbortReason::kUnexpectedValue);
    }
  } else if (NodeTypeIs(assumed_input_type, NodeType::kNumberOrBoolean)) {
    // Check if HeapNumber or Boolean, jump to fail otherwise.
    MaglevAssembler::TemporaryRegisterScope temps(masm);
    Register map = temps.AcquireScratch();

#if V8_STATIC_ROOTS_BOOL
    static_assert(StaticReadOnlyRoot::kBooleanMap + Map::kSize ==
                  StaticReadOnlyRoot::kHeapNumberMap);
    __ LoadMapForCompare(map, value);
    if (fail) {
      __ JumpIfObjectNotInRange(map, StaticReadOnlyRoot::kBooleanMap,
                                StaticReadOnlyRoot::kHeapNumberMap, fail);
    } else {
      __ AssertObjectInRange(map, StaticReadOnlyRoot::kBooleanMap,
                             StaticReadOnlyRoot::kHeapNumberMap,
                             AbortReason::kUnexpectedValue);
    }
#else
    Label done;
    __ LoadMap(map, value);
    __ CompareRoot(map, RootIndex::kHeapNumberMap);
    __ JumpIf(kEqual, &done);
    __ CompareRoot(map, RootIndex::kBooleanMap);
    if (fail) {
      __ JumpIf(kNotEqual, fail);
    } else {
      __ Assert(kEqual, AbortReason::kUnexpectedValue);
    }
    __ bind(&done);
#endif
  } else if (NodeTypeIs(assumed_input_type, NodeType::kNumberOrUndefined)) {
    // Check if HeapNumber or Undefined, jump to fail otherwise.
    MaglevAssembler::TemporaryRegisterScope temps(masm);
    Register map = temps.AcquireScratch();

    Label done;
    __ LoadMap(map, value);
    __ CompareRoot(map, RootIndex::kHeapNumberMap);
    __ JumpIf(kEqual, &done);
    __ CompareRoot(map, RootIndex::kUndefinedMap);
    if (fail) {
      __ JumpIf(kNotEqual, fail);
    } else {
      __ Assert(kEqual, AbortReason::kUnexpectedValue);
    }
    __ bind(&done);
  } else {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    // Check if HeapNumber or Oddball, jump to fail otherwise.
    if (fail) {
      __ JumpIfObjectTypeNotInRange(value, InstanceType::HEAP_NUMBER_TYPE,
                                    InstanceType::ODDBALL_TYPE, fail);
    } else {
      __ AssertObjectTypeInRange(value, InstanceType::HEAP_NUMBER_TYPE,
                                 InstanceType::ODDBALL_TYPE,
                                 AbortReason::kUnexpectedValue);
    }
  }
}

void TryUnboxNumberOrOddball(MaglevAssembler* masm, DoubleRegister dst,
                             Register clobbered_src,
                             NodeType assumed_input_type, Label* fail) {
  Label is_not_smi, done;
  // Check if Smi.
  __ JumpIfNotSmi(clobbered_src, &is_not_smi, Label::kNear);
  // If Smi, convert to Float64.
  __ SmiToInt32(clobbered_src);
  __ Int32ToDouble(dst, clobbered_src);
  __ Jump(&done);
  __ bind(&is_not_smi);
  JumpToFailIfNotHeapNumberOrOddball(masm, clobbered_src, assumed_input_type,
                                     fail);
  __ LoadHeapNumberOrOddballValue(dst, clobbered_src);
  __ bind(&done);
}

}  // namespace

void CheckedNumberOrOddballToFloat64::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedNumberOrOddballToFloat64::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  TryUnboxNumberOrOddball(masm, ToDoubleRegister(result()), value,
                          assumed_input_type(),
                          __ GetDeoptLabel(this, deoptimize_reason()));
}

void CheckedNumberToFloat64::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedNumberToFloat64::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  TryUnboxNumberOrOddball(
      masm, ToDoubleRegister(result()), value, NodeType::kNumber,
      __ GetDeoptLabel(this, DeoptimizeReason::kNotANumber));
}

void CheckedNumberOrOddballToHoleyFloat64::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedNumberOrOddballToHoleyFloat64::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register src = ToRegister(ValueInput());
  DoubleRegister dst = ToDoubleRegister(result());
  Label* fail = __ GetDeoptLabel(this, deoptimize_reason());

  Label is_not_smi, done;
  // Check if Smi.
  __ JumpIfNotSmi(src, &is_not_smi, Label::kNear);
  // If Smi, convert to Float64.
  __ SmiToInt32(src);
  __ Int32ToDouble(dst, src);
  __ Jump(&done);
  __ bind(&is_not_smi);
  JumpToFailIfNotHeapNumberOrOddball(masm, src, assumed_input_type(), fail);
  __ LoadHeapNumberOrOddballValue(dst, src);
  __ JumpIfNotObjectType(src, InstanceType::HEAP_NUMBER_TYPE, &done,
                         Label::kNear);
  __ Float64SilenceNan(dst);
  __ bind(&done);
}

void UnsafeNumberOrOddballToFloat64::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineAsRegister(this);
}
void UnsafeNumberOrOddballToFloat64::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  TryUnboxNumberOrOddball(masm, ToDoubleRegister(result()), value,
                          assumed_input_type(), nullptr);
}

void UnsafeNumberToFloat64::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineAsRegister(this);
}
void UnsafeNumberToFloat64::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  TryUnboxNumberOrOddball(masm, ToDoubleRegister(result()), value,
                          NodeType::kNumber, nullptr);
}

void UnsafeNumberOrOddballToHoleyFloat64::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  DefineAsRegister(this);
}
void UnsafeNumberOrOddballToHoleyFloat64::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register src = ToRegister(ValueInput());
  DoubleRegister dst = ToDoubleRegister(result());

  Label is_not_smi, done;
  // Check if Smi.
  __ JumpIfNotSmi(src, &is_not_smi, Label::kNear);
  // If Smi, convert to Float64.
  __ SmiToInt32(src);
  __ Int32ToDouble(dst, src);
  __ Jump(&done);
  __ bind(&is_not_smi);
  JumpToFailIfNotHeapNumberOrOddball(masm, src, assumed_input_type(), nullptr);
  __ LoadHeapNumberOrOddballValue(dst, src);
  __ JumpIfNotObjectType(src, InstanceType::HEAP_NUMBER_TYPE, &done,
                         Label::kNear);
  __ Float64SilenceNan(dst);
  __ bind(&done);
}

void CheckedNumberToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
  set_double_temporaries_needed(1);
}
void CheckedNumberToInt32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_value = temps.AcquireDouble();
  Register value = ToRegister(ValueInput());
  Label is_not_smi, done;
  Label* deopt_label = __ GetDeoptLabel(this, DeoptimizeReason::kNotInt32);
  // Check if Smi.
  __ JumpIfNotSmi(value, &is_not_smi, Label::kNear);
  __ SmiToInt32(ToRegister(result()), value);
  __ Jump(&done);
  __ bind(&is_not_smi);
  // Check if Number.
  JumpToFailIfNotHeapNumberOrOddball(masm, value, NodeType::kNumber,
                                     deopt_label);
  __ LoadHeapNumberValue(double_value, value);
  __ TryTruncateDoubleToInt32(ToRegister(result()), double_value, deopt_label);
  __ bind(&done);
}

namespace {

void EmitTruncateNumberOrOddballToInt32(MaglevAssembler* masm, Register value,
                                        Register result_reg,
                                        NodeType assumed_input_type,
                                        Label* not_a_number) {
  Label is_not_smi, done;
  // Check if Smi.
  __ JumpIfNotSmi(value, &is_not_smi, Label::kNear);
  // If Smi, convert to Int32.
  __ SmiToInt32(value);
  __ Jump(&done, Label::kNear);
  __ bind(&is_not_smi);
  JumpToFailIfNotHeapNumberOrOddball(masm, value, assumed_input_type,
                                     not_a_number);
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_value = temps.AcquireScratchDouble();
  __ LoadHeapNumberOrOddballValue(double_value, value);
  __ TruncateDoubleToInt32(result_reg, double_value);
  __ bind(&done);
}

}  // namespace

void CheckedObjectToIndex::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
  set_double_temporaries_needed(1);
}
void CheckedObjectToIndex::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  Register result_reg = ToRegister(result());
  ZoneLabelRef done(masm);
  __ JumpIfNotSmi(
      object,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, Register object, Register result_reg,
             ZoneLabelRef done, CheckedObjectToIndex* node) {
            {
              MaglevAssembler::TemporaryRegisterScope temps(masm);
              Register map = temps.AcquireScratch();
              Label check_string;
              __ LoadMapForCompare(map, object);
              __ JumpIfNotRoot(map, RootIndex::kHeapNumberMap, &check_string,
                               v8_flags.deopt_every_n_times > 0 ? Label::kFar
                                                                : Label::kNear);
              {
                DoubleRegister number_value = temps.AcquireDouble();
                __ LoadHeapNumberValue(number_value, object);
                __ TryChangeFloat64ToIndex(
                    result_reg, number_value, *done,
                    __ GetDeoptLabel(node, DeoptimizeReason::kNotInt32));
              }
              __ bind(&check_string);
              // The IC will go generic if it encounters something other than a
              // Number or String key.
              __ JumpIfStringMap(
                  map, __ GetDeoptLabel(node, DeoptimizeReason::kNotInt32),
                  Label::kFar, false);
            }

            {
              // TODO(verwaest): Load the cached number from the string hash.
              RegisterSnapshot snapshot = node->register_snapshot();
              snapshot.live_registers.clear(result_reg);
              DCHECK(!snapshot.live_tagged_registers.has(result_reg));
              {
                SaveRegisterStateForCall save_register_state(masm, snapshot);
                AllowExternalCallThatCantCauseGC scope(masm);
                __ PrepareCallCFunction(1);
                __ Move(kCArgRegs[0], object);
                __ CallCFunction(
                    ExternalReference::string_to_array_index_function(), 1);
                // No need for safepoint since this is a fast C call.
                // The callee returns an int32_t, which leaves the upper half
                // of the return register unspecified on some ABIs.
                __ SignExtend32To64Bits(result_reg, kReturnRegister0);
              }
              __ CompareInt32AndJumpIf(
                  result_reg, 0, kLessThan,
                  __ GetDeoptLabel(node, DeoptimizeReason::kNotInt32));
              __ Jump(*done);
            }
          },
          object, result_reg, done, this));

  // If we didn't enter the deferred block, we're a Smi.
  __ SmiToInt32(result_reg, object);
  __ bind(*done);
}

void TruncateCheckedNumberOrOddballToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void TruncateCheckedNumberOrOddballToInt32::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  Register result_reg = ToRegister(result());
  DCHECK_EQ(value, result_reg);
  Label* deopt_label =
      __ GetDeoptLabel(this, DeoptimizeReason::kNotANumberOrOddball);
  EmitTruncateNumberOrOddballToInt32(masm, value, result_reg,
                                     assumed_input_type(), deopt_label);
}

void TruncateUnsafeNumberOrOddballToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void TruncateUnsafeNumberOrOddballToInt32::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  Register result_reg = ToRegister(result());
  DCHECK_EQ(value, result_reg);
  EmitTruncateNumberOrOddballToInt32(masm, value, result_reg,
                                     assumed_input_type(), nullptr);
}

void ChangeInt32ToFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ChangeInt32ToFloat64::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  __ Int32ToDouble(ToDoubleRegister(result()), ToRegister(ValueInput()));
}

void ChangeInt32ToHoleyFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ChangeInt32ToHoleyFloat64::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  __ Int32ToDouble(ToDoubleRegister(result()), ToRegister(ValueInput()));
}

void ChangeUint32ToFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ChangeUint32ToFloat64::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ Uint32ToDouble(ToDoubleRegister(result()), ToRegister(ValueInput()));
}

void ChangeUint32ToHoleyFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ChangeUint32ToHoleyFloat64::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  __ Uint32ToDouble(ToDoubleRegister(result()), ToRegister(ValueInput()));
}

void ChangeIntPtrToFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ChangeIntPtrToFloat64::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ IntPtrToDouble(ToDoubleRegister(result()), ToRegister(ValueInput()));
}

void CheckMaps::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
  set_temporaries_needed(MapCompare::TemporaryCount(maps_.size()));
}

void CheckMaps::GenerateCode(MaglevAssembler* masm,
                             const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());

  // We emit an unconditional deopt if we intersect the map sets and the
  // intersection is empty.
  DCHECK(!maps().is_empty());

  bool maps_include_heap_number = compiler::AnyMapIsHeapNumber(maps());

  // Experimentally figured out map limit (with slack) which allows us to use
  // near jumps in the code below. If --deopt-every-n-times is on, we generate
  // a bit more code, so disable the near jump optimization.
  constexpr int kMapCountForNearJumps = kTaggedSize == 4 ? 10 : 5;
  Label::Distance jump_distance = (maps().size() <= kMapCountForNearJumps &&
                                   v8_flags.deopt_every_n_times <= 0)
                                      ? Label::Distance::kNear
                                      : Label::Distance::kFar;

  Label done;
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    if (maps_include_heap_number) {
      // Smis count as matching the HeapNumber map, so we're done.
      __ JumpIfSmi(object, &done, jump_distance);
    } else {
      __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kWrongMap);
    }
  }

  MapCompare map_compare(masm, object, maps_.size());
  size_t map_count = maps().size();
  for (size_t i = 0; i < map_count - 1; ++i) {
    Handle<Map> map = maps().at(i).object();
    map_compare.Generate(map, kEqual, &done, jump_distance);
  }
  Handle<Map> last_map = maps().at(map_count - 1).object();
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap);
  map_compare.Generate(last_map, kNotEqual, fail);
  __ bind(&done);
}

int CheckHomomorphicMap::MaxCallStackArgs() const {
  return WriteBarrierDescriptor::GetStackParameterCount();
}
void CheckHomomorphicMap::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  set_temporaries_needed(3);
}
void CheckHomomorphicMap::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register map = temps.Acquire();
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();

  Label done;
  // Smis can deopt directly: UpdateHomomorphicIC only caches own-field Smi
  // handlers and never caches heap_number_map.
  static_assert(HEAP_NUMBER_TYPE <= LAST_SPECIAL_RECEIVER_TYPE);
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kWrongMap);
  }
  __ LoadMap(map, object);

  uint32_t length = homomorphic_array().length().value();
  // The length is always a power of 2.
  DCHECK(base::bits::IsPowerOfTwo(length));

  // 1. Check cache.
  {
    Register cache_index = scratch;
    Register array = scratch2;

    __ LoadBitsFromWord32(cache_index, map,
                          base::bits::CountTrailingZeros(length),
                          kTaggedSizeLog2);

    __ Move(array, homomorphic_array().object());

    // Reading the array entry clobbers the array.
    Register array_entry = array;
    __ LoadTaggedFieldByIndex(array_entry, array, cache_index, kTaggedSize,
                              OFFSET_OF_DATA_START(WeakHomomorphicFixedArray));

    Register weak_map = scratch;  // reuse cache_index register
    __ MakeWeak(weak_map, map);

    __ CompareTaggedAndJumpIf(array_entry, weak_map, kEqual, &done);
  }

  int descriptor_index =
      LoadHandler::DescriptorIndexBits::decode(handler_value_);

  // Reject special receivers. Access checks and named interceptors imply
  // special receiver.
  __ CompareInstanceTypeAndJumpIf(
      map, LAST_SPECIAL_RECEIVER_TYPE, kUnsignedLessThanEqual,
      __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap), Label::kFar);

  // 1. Check descriptor count.
  Register descriptor_count = scratch;
  __ LoadInt32(descriptor_count,
               FieldMemOperand(map, offsetof(Map, bit_field3_)));
  __ AndInt32(descriptor_count, Map::Bits3::NumberOfOwnDescriptorsBits::kMask);

  // Check if descriptor_index (encoded) < scratch.
  // If scratch <= encoded(descriptor_index), deopt.
  int encoded_descriptor_index =
      Map::Bits3::NumberOfOwnDescriptorsBits::encode(descriptor_index);
  __ CompareInt32AndJumpIf(descriptor_count, encoded_descriptor_index,
                           kUnsignedLessThanEqual,
                           __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap));
  descriptor_count = Register::no_reg();

  // 2. Load descriptor array.
  __ LoadTaggedField(
      scratch, FieldMemOperand(map, offsetof(Map, instance_descriptors_)));

  // 3. Check key.
  Register descriptor_key = scratch2;
  int key_offset = DescriptorArray::OffsetOfDescriptorAt(descriptor_index) +
                   DescriptorArray::kEntryKeyOffset;
  __ LoadTaggedField(descriptor_key, scratch, key_offset);
  __ CompareTaggedAndJumpIf(
      descriptor_key, name_.object(), kNotEqual,
      __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap));
  descriptor_key = Register::no_reg();

  // 4. Check details.
  Register descriptor_entry = scratch2;
  int details_offset = DescriptorArray::OffsetOfDescriptorAt(descriptor_index) +
                       DescriptorArray::kEntryDetailsOffset;
  __ LoadAndUntagTaggedSignedField(descriptor_entry, scratch, details_offset);

  // 4a. Check kind, location, and storage location.
  uint16_t storage_offset =
      LoadHandler::StorageOffsetInWordsBits::decode(handler_value_);
  bool is_inobject = LoadHandler::IsInobjectBits::decode(handler_value_);
  bool is_double = LoadHandler::IsDoubleBits::decode(handler_value_);
  uint32_t expected_details_mask = PropertyDetails::KindField::kMask |
                                   PropertyDetails::LocationField::kMask |
                                   PropertyDetails::OffsetInWordsField::kMask |
                                   PropertyDetails::InObjectField::kMask;
  uint32_t expected_details =
      PropertyDetails::KindField::encode(PropertyKind::kData) |
      PropertyDetails::LocationField::encode(PropertyLocation::kField) |
      PropertyDetails::OffsetInWordsField::encode(storage_offset) |
      PropertyDetails::InObjectField::encode(is_inobject);
  if (is_double) {
    // 4b. Check Representation is exactly double, if needed.
    expected_details_mask |= PropertyDetails::RepresentationField::kMask;
    expected_details |= PropertyDetails::RepresentationField::encode(
        PropertyDetails::EncodeRepresentation(Representation::Double()));
  }

  __ AndInt32(scratch, descriptor_entry, expected_details_mask);
  __ CompareInt32AndJumpIf(scratch, static_cast<int32_t>(expected_details),
                           kNotEqual,
                           __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap));

  if (!is_double) {
    // 4b. Check Representation is NOT double. If we wanted a double
    // representation, we would have checked it already as part of the expected
    // details check.
    uint32_t repr_mask = PropertyDetails::RepresentationField::kMask;
    uint32_t expected_repr = PropertyDetails::RepresentationField::encode(
        PropertyDetails::EncodeRepresentation(Representation::Double()));

    __ AndInt32(scratch, descriptor_entry, repr_mask);
    __ CompareInt32AndJumpIf(
        scratch, static_cast<int32_t>(expected_repr), kEqual,
        __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap));
  }

  // 5. Update cache.
  {
    Register cache_index = scratch;
    Register array = scratch2;
    __ LoadBitsFromWord32(cache_index, map,
                          base::bits::CountTrailingZeros(length),
                          kTaggedSizeLog2);

    // map is clobbered here with a weak ptr tag.
    Register weak_map = map;
    __ MakeWeak(weak_map, map);

    __ Move(array, homomorphic_array().object());
    __ StoreFixedArrayElementWithWriteBarrier(array, cache_index, weak_map,
                                              register_snapshot());
  }

  __ bind(&done);
}

int CheckMapsWithMigrationAndDeopt::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(
                Runtime::kTryMigrateInstanceAndMarkMapAsMigrationTarget)
                ->nargs,
            1);
  return 1;
}

void CheckMapsWithMigrationAndDeopt::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
  set_temporaries_needed(MapCompare::TemporaryCount(maps_.size()));
}

void CheckMapsWithMigrationAndDeopt::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());

  // We emit an unconditional deopt if we intersect the map sets and the
  // intersection is empty.
  DCHECK(!maps().is_empty());

  bool maps_include_heap_number = compiler::AnyMapIsHeapNumber(maps());

  // Experimentally figured out map limit (with slack) which allows us to use
  // near jumps in the code below. If --deopt-every-n-times is on, we generate
  // a bit more code, so disable the near jump optimization.
  constexpr int kMapCountForNearJumps = kTaggedSize == 4 ? 10 : 5;
  Label::Distance jump_distance = (maps().size() <= kMapCountForNearJumps &&
                                   v8_flags.deopt_every_n_times <= 0)
                                      ? Label::Distance::kNear
                                      : Label::Distance::kFar;

  Label done;
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    if (maps_include_heap_number) {
      // Smis count as matching the HeapNumber map, so we're done.
      __ JumpIfSmi(object, &done, jump_distance);
    } else {
      __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kWrongMap);
    }
  }

  MapCompare map_compare(masm, object, maps_.size());
  size_t map_count = maps().size();
  for (size_t i = 0; i < map_count - 1; ++i) {
    Handle<Map> map = maps().at(i).object();
    map_compare.Generate(map, kEqual, &done, jump_distance);
  }

  Handle<Map> last_map = maps().at(map_count - 1).object();
  map_compare.Generate(
      last_map, kNotEqual,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, RegisterSnapshot register_snapshot,
             MapCompare map_compare, CheckMapsWithMigrationAndDeopt* node) {
            Label* deopt = __ GetDeoptLabel(node, DeoptimizeReason::kWrongMap);
            // If the map is not deprecated, we fail the map check.
            __ TestInt32AndJumpIfAllClear(
                FieldMemOperand(map_compare.GetMap(),
                                offsetof(Map, bit_field3_)),
                Map::Bits3::IsDeprecatedBit::kMask, deopt);

            // Otherwise, try migrating the object.
            __ TryMigrateInstanceAndMarkMapAsMigrationTarget(
                map_compare.GetObject(), register_snapshot);
            // Deopt even if the migration was successful.
            __ JumpToDeopt(deopt);
          },
          register_snapshot(), map_compare, this));
  // If the jump to deferred code was not taken, the map was equal to the
  // last map.
  __ bind(&done);
}

int CheckMapsWithMigration::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kTryMigrateInstance)->nargs, 1);
  return 1;
}

void CheckMapsWithMigration::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
  set_temporaries_needed(MapCompare::TemporaryCount(maps_.size()));
}

void CheckMapsWithMigration::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  // We emit an unconditional deopt if we intersect the map sets and the
  // intersection is empty.
  DCHECK(!maps().is_empty());

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register object = ToRegister(ReceiverInput());

  bool maps_include_heap_number = compiler::AnyMapIsHeapNumber(maps());

  ZoneLabelRef map_checks(masm), done(masm);

  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    if (maps_include_heap_number) {
      // Smis count as matching the HeapNumber map, so we're done.
      __ JumpIfSmi(object, *done);
    } else {
      __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kWrongMap);
    }
  }

  // If we jump from here from the deferred code (below), we need to reload
  // the map.
  __ bind(*map_checks);

  RegisterSnapshot save_registers = register_snapshot();
  // Make sure that the object register is not clobbered by the
  // Runtime::kMigrateInstance runtime call. It's ok to clobber the register
  // where the object map is, since the map is reloaded after the runtime call.
  save_registers.live_registers.set(object);
  save_registers.live_tagged_registers.set(object);

  size_t map_count = maps().size();
  bool has_migration_targets = false;
  MapCompare map_compare(masm, object, maps_.size());
  Handle<Map> map_handle;
  for (size_t i = 0; i < map_count; ++i) {
    map_handle = maps().at(i).object();
    const bool last_map = (i == map_count - 1);
    if (!last_map) {
      map_compare.Generate(map_handle, kEqual, *done);
    }
    if (map_handle->is_migration_target()) {
      has_migration_targets = true;
    }
  }
  DCHECK(has_migration_targets);
  USE(has_migration_targets);

  map_compare.Generate(
      map_handle, kNotEqual,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, RegisterSnapshot register_snapshot,
             ZoneLabelRef map_checks, MapCompare map_compare,
             CheckMapsWithMigration* node) {
            Label* deopt = __ GetDeoptLabel(node, DeoptimizeReason::kWrongMap);
            // If the map is not deprecated, we fail the map check.
            __ TestInt32AndJumpIfAllClear(
                FieldMemOperand(map_compare.GetMap(),
                                offsetof(Map, bit_field3_)),
                Map::Bits3::IsDeprecatedBit::kMask, deopt);

            // Otherwise, try migrating the object.
            __ TryMigrateInstance(map_compare.GetObject(), register_snapshot,
                                  deopt);
            __ Jump(*map_checks);
            // We'll need to reload the map since it might have changed; it's
            // done right after the map_checks label.
          },
          save_registers, map_checks, map_compare, this));
  // If the jump to deferred code was not taken, the map was equal to the
  // last map.
  __ bind(*done);
}

void CheckMapsWithAlreadyLoadedMap::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
  UseRegister(MapInput());
}

void CheckMapsWithAlreadyLoadedMap::GenerateCode(MaglevAssembler* masm,
                                                 const ProcessingState& state) {
  Register map = ToRegister(MapInput());

  // We emit an unconditional deopt if we intersect the map sets and the
  // intersection is empty.
  DCHECK(!maps().is_empty());

  // CheckMapsWithAlreadyLoadedMap can only be used in contexts where SMIs /
  // HeapNumbers don't make sense (e.g., if we're loading properties from them).
  DCHECK(!compiler::AnyMapIsHeapNumber(maps()));

  // Experimentally figured out map limit (with slack) which allows us to use
  // near jumps in the code below. If --deopt-every-n-times is on, we generate
  // a bit more code, so disable the near jump optimization.
  constexpr int kMapCountForNearJumps = kTaggedSize == 4 ? 10 : 5;
  Label::Distance jump_distance = (maps().size() <= kMapCountForNearJumps &&
                                   v8_flags.deopt_every_n_times <= 0)
                                      ? Label::Distance::kNear
                                      : Label::Distance::kFar;

  Label done;
  size_t map_count = maps().size();
  for (size_t i = 0; i < map_count - 1; ++i) {
    Handle<Map> map_at_i = maps().at(i).object();
    __ CompareTaggedAndJumpIf(map, map_at_i, kEqual, &done, jump_distance);
  }
  Handle<Map> last_map = maps().at(map_count - 1).object();
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kWrongMap);
  __ CompareTaggedAndJumpIf(map, last_map, kNotEqual, fail);
  __ bind(&done);
}

int MigrateMapIfNeeded::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kTryMigrateInstance)->nargs, 1);
  return 1;
}

void MigrateMapIfNeeded::SetValueLocationConstraints() {
  UseRegister(MapInput());
  UseRegister(ReceiverInput());
  DefineSameAsFirst(this);
}

void MigrateMapIfNeeded::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register object = ToRegister(ReceiverInput());
  Register map = ToRegister(MapInput());
  DCHECK_EQ(map, ToRegister(result()));

  ZoneLabelRef done(masm);

  RegisterSnapshot save_registers = register_snapshot();
  // Make sure that the object register are not clobbered by TryMigrateInstance
  // (which does a runtime call). We need the object register for reloading the
  // map. It's okay to clobber the map register, since we will always reload (or
  // deopt) after the runtime call.
  save_registers.live_registers.set(object);
  save_registers.live_tagged_registers.set(object);

  // If the map is deprecated, jump to the deferred code which will migrate it.
  __ TestInt32AndJumpIfAnySet(
      FieldMemOperand(map, offsetof(Map, bit_field3_)),
      Map::Bits3::IsDeprecatedBit::kMask,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, RegisterSnapshot register_snapshot,
             ZoneLabelRef done, Register object, Register map,
             MigrateMapIfNeeded* node) {
            Label* deopt = __ GetDeoptLabel(node, DeoptimizeReason::kWrongMap);
            __ TryMigrateInstance(object, register_snapshot, deopt);
            // Reload the map since TryMigrateInstance might have changed it.
            __ LoadTaggedField(map, object, offsetof(HeapObject, map_));
            __ Jump(*done);
          },
          save_registers, done, object, map, this));

  // No migration needed. Return the original map. We already have it in the
  // first input register which is the same as the return register.

  __ bind(*done);
}

int DeleteProperty::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kDeleteProperty>::type;
  return D::GetStackParameterCount();
}
void DeleteProperty::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kDeleteProperty>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kObject));
  UseFixed(KeyInput(), D::GetRegisterParameter(D::kKey));
  DefineAsFixed(this, kReturnRegister0);
}
void DeleteProperty::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  __ CallBuiltin<Builtin::kDeleteProperty>(
      ContextInput(),                         // context
      ObjectInput(),                          // object
      KeyInput(),                             // key
      Smi::FromInt(static_cast<int>(mode()))  // language mode
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int ForInPrepare::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kForInPrepare>::type;
  return D::GetStackParameterCount();
}
void ForInPrepare::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kForInPrepare>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(EnumeratorInput(), D::GetRegisterParameter(D::kEnumerator));
  DefineAsFixed(this, kReturnRegister0);
}
void ForInPrepare::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  __ CallBuiltin<Builtin::kForInPrepare>(
      ContextInput(),                               // context
      EnumeratorInput(),                            // enumerator
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
}

int ForInNext::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kForInNext>::type;
  return D::GetStackParameterCount();
}
void ForInNext::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kForInNext>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ReceiverInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(CacheArrayInput(), D::GetRegisterParameter(D::kCacheArray));
  UseFixed(CacheTypeInput(), D::GetRegisterParameter(D::kCacheType));
  UseFixed(CacheIndexInput(), D::GetRegisterParameter(D::kCacheIndex));
  DefineAsFixed(this, kReturnRegister0);
}
void ForInNext::GenerateCode(MaglevAssembler* masm,
                             const ProcessingState& state) {
  __ CallBuiltin<Builtin::kForInNext>(ContextInput(),      // context
                                      feedback().index(),  // feedback slot
                                      ReceiverInput(),     // receiver
                                      CacheArrayInput(),   // cache array
                                      CacheTypeInput(),    // cache type
                                      CacheIndexInput(),   // cache index
                                      feedback().vector    // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int GetIterator::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kGetIteratorWithFeedback>::type;
  return D::GetStackParameterCount();
}
void GetIterator::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kGetIteratorWithFeedback>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ReceiverInput(), D::GetRegisterParameter(D::kReceiver));
  DefineAsFixed(this, kReturnRegister0);
}
void GetIterator::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  __ CallBuiltin<Builtin::kGetIteratorWithFeedback>(
      ContextInput(),                        // context
      ReceiverInput(),                       // receiver
      TaggedIndex::FromIntptr(load_slot()),  // feedback load slot
      TaggedIndex::FromIntptr(call_slot()),  // feedback call slot
      feedback()                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

namespace {

// The constraints of a compare that reads its inputs through the Input
// overloads of MaglevAssembler::CompareInt32AndJumpIf and
// CompareInt32AndBranch: a constant input is read as an immediate and needs
// no register.
void UseRegisterOrImmediate(Input left, Input right) {
  if (MaglevAssembler::TryGetInt32Immediate(right)) {
    UseRegister(left);
    UseAny(right);
  } else if (MaglevAssembler::TryGetInt32Immediate(left)) {
    UseAny(left);
    UseRegister(right);
  } else {
    UseRegister(left);
    UseRegister(right);
  }
}

void GenerateWord32Compare(MaglevAssembler* masm, Input left, Input right,
                           Condition condition, Register result) {
  Label is_true, end;
  __ CompareInt32AndJumpIf(left, right, condition, &is_true,
                           Label::Distance::kNear);
  // TODO(leszeks): Investigate loading existing materialisations of roots here,
  // if available.
  __ LoadRoot(result, RootIndex::kFalseValue);
  __ Jump(&end);
  {
    __ bind(&is_true);
    __ LoadRoot(result, RootIndex::kTrueValue);
  }
  __ bind(&end);
}

}  // namespace

void Int32Compare::SetValueLocationConstraints() {
  UseRegisterOrImmediate(LeftInput(), RightInput());
  DefineAsRegister(this);
}

void Int32Compare::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  GenerateWord32Compare(masm, LeftInput(), RightInput(),
                        ConditionFor(operation()), ToRegister(result()));
}

void Uint32Compare::SetValueLocationConstraints() {
  UseRegisterOrImmediate(LeftInput(), RightInput());
  DefineAsRegister(this);
}

void Uint32Compare::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  GenerateWord32Compare(masm, LeftInput(), RightInput(),
                        UnsignedConditionFor(operation()),
                        ToRegister(result()));
}

void Int32ToBoolean::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}

void Int32ToBoolean::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  Register result = ToRegister(this->result());
  Label is_true, end;
  __ CompareInt32AndJumpIf(ToRegister(ValueInput()), 0, kNotEqual, &is_true,
                           Label::Distance::kNear);
  // TODO(leszeks): Investigate loading existing materialisations of roots here,
  // if available.
  __ LoadRoot(result, flip() ? RootIndex::kTrueValue : RootIndex::kFalseValue);
  __ Jump(&end);
  {
    __ bind(&is_true);
    __ LoadRoot(result,
                flip() ? RootIndex::kFalseValue : RootIndex::kTrueValue);
  }
  __ bind(&end);
}

void IntPtrToBoolean::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}

void IntPtrToBoolean::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  Register result = ToRegister(this->result());
  Label is_true, end;
  __ CompareIntPtrAndJumpIf(ToRegister(ValueInput()), 0, kNotEqual, &is_true,
                            Label::Distance::kNear);
  // TODO(leszeks): Investigate loading existing materialisations of roots here,
  // if available.
  __ LoadRoot(result, flip() ? RootIndex::kTrueValue : RootIndex::kFalseValue);
  __ Jump(&end);
  {
    __ bind(&is_true);
    __ LoadRoot(result,
                flip() ? RootIndex::kFalseValue : RootIndex::kTrueValue);
  }
  __ bind(&end);
}

void Float64Compare::SetValueLocationConstraints() {
  UseRegister(LeftInput());
  UseRegister(RightInput());
  DefineAsRegister(this);
}

void Float64Compare::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  DoubleRegister left = ToDoubleRegister(LeftInput());
  DoubleRegister right = ToDoubleRegister(RightInput());
  Register result = ToRegister(this->result());
  Label is_false, end;
  __ CompareFloat64AndJumpIf(left, right,
                             NegateCondition(ConditionForFloat64(operation())),
                             &is_false, &is_false, Label::Distance::kNear);
  // TODO(leszeks): Investigate loading existing materialisations of roots here,
  // if available.
  __ LoadRoot(result, RootIndex::kTrueValue);
  __ Jump(&end);
  {
    __ bind(&is_false);
    __ LoadRoot(result, RootIndex::kFalseValue);
  }
  __ bind(&end);
}

void Float64SameValue::SetValueLocationConstraints() {
  UseRegister(LeftInput());
  UseRegister(RightInput());
  set_temporaries_needed(2);
  DefineAsRegister(this);
}

void Float64SameValue::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register left_bits = temps.Acquire();
  Register right_bits = temps.Acquire();
  DoubleRegister left = ToDoubleRegister(LeftInput());
  DoubleRegister right = ToDoubleRegister(RightInput());
  Register result = ToRegister(this->result());
  Label is_true, is_false, maybe_nan, end;
  __ CompareFloat64AndJumpIf(left, right, kNotEqual, &is_false, &maybe_nan);
  // Two doubles that compare equal have the same bits, except for +0 and -0.
  // Those differ in their sign bit, so comparing the high words is enough.
  __ Float64ExtractHighWord32(left_bits, left);
  __ Float64ExtractHighWord32(right_bits, right);
  __ CompareInt32AndJumpIf(left_bits, right_bits, kNotEqual, &is_false);
  __ Jump(&is_true);
  {
    // The comparison above was unordered, so at least one side is a NaN. NaN is
    // same-value as itself, but not as any other value.
    __ bind(&maybe_nan);
    __ JumpIfNotNan(left, &is_false);
    __ JumpIfNotNan(right, &is_false);
  }
  __ bind(&is_true);
  __ LoadRoot(result, RootIndex::kTrueValue);
  __ Jump(&end);
  {
    __ bind(&is_false);
    __ LoadRoot(result, RootIndex::kFalseValue);
  }
  __ bind(&end);
}

void Float64IsNan::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Float64IsNan::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  Register result = ToRegister(this->result());
  Label is_nan, end;
  __ JumpIfNan(ToDoubleRegister(ValueInput()), &is_nan, Label::Distance::kNear);
  __ LoadRoot(result, flip() ? RootIndex::kTrueValue : RootIndex::kFalseValue);
  __ Jump(&end, Label::Distance::kNear);
  {
    __ bind(&is_nan);
    __ LoadRoot(result,
                flip() ? RootIndex::kFalseValue : RootIndex::kTrueValue);
  }
  __ bind(&end);
}

void Float64ToBoolean::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_double_temporaries_needed(1);
  DefineAsRegister(this);
}
void Float64ToBoolean::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_scratch = temps.AcquireDouble();
  Register result = ToRegister(this->result());
  Label is_false, end;

  __ Move(double_scratch, 0.0);
  __ CompareFloat64AndJumpIf(ToDoubleRegister(ValueInput()), double_scratch,
                             kEqual, &is_false, &is_false,
                             Label::Distance::kNear);

  __ LoadRoot(result, flip() ? RootIndex::kFalseValue : RootIndex::kTrueValue);
  __ Jump(&end);
  {
    __ bind(&is_false);
    __ LoadRoot(result,
                flip() ? RootIndex::kTrueValue : RootIndex::kFalseValue);
  }
  __ bind(&end);
}

void CheckedHoleyFloat64ToFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
  set_temporaries_needed(1);
}
void CheckedHoleyFloat64ToFloat64::GenerateCode(MaglevAssembler* masm,
                                                const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  auto scratch = temps.Acquire();
  Label* deopt_label = __ GetDeoptLabel(this, DeoptimizeReason::kHole);
  __ JumpIfHoleNan(ToDoubleRegister(ValueInput()), scratch, deopt_label);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  __ JumpIfUndefinedNan(ToDoubleRegister(ValueInput()), scratch, deopt_label);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
}

void UnsafeHoleyFloat64ToFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnsafeHoleyFloat64ToFloat64::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {}

void LoadFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void LoadFloat64::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ AssertNotSmi(object);
  __ LoadFloat64(ToDoubleRegister(result()), FieldMemOperand(object, offset()));
}

void LoadInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void LoadInt32::GenerateCode(MaglevAssembler* masm,
                             const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ AssertNotSmi(object);
  __ LoadInt32(ToRegister(result()), FieldMemOperand(object, offset()));
}

void LoadUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void LoadUint32::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ AssertNotSmi(object);
  __ LoadUnsignedField(ToRegister(result()), FieldMemOperand(object, offset()),
                       4);
}

void LoadTaggedField::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void LoadTaggedField::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ AssertNotSmi(object);
  if (this->decompresses_tagged_result()) {
    __ LoadTaggedField(ToRegister(result()), object, offset());
  } else {
    __ LoadTaggedFieldWithoutDecompressing(ToRegister(result()), object,
                                           offset());
  }
}

void LoadContextSlot::SetValueLocationConstraints() {
  UseRegister(ContextInput());
  set_temporaries_needed(2);
  set_double_temporaries_needed(1);
  DefineAsRegister(this);
}

void LoadContextSlot::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register script_context = ToRegister(ContextInput());
  Register value = ToRegister(result());
  Register scratch = temps.Acquire();
  ZoneLabelRef done(masm);

  // Load value from context.
  __ LoadTaggedField(value, script_context, offset());

  // Check if an ContextCell
  __ JumpIfSmi(value, *done);
  __ CompareMapWithRoot(value, RootIndex::kContextCellMap, scratch);
  __ JumpToDeferredIf(
      kEqual,
      [](MaglevAssembler* masm, Register value, Register scratch,
         LoadContextSlot* node, ZoneLabelRef done) {
        MaglevAssembler::TemporaryRegisterScope temps(masm);
        DoubleRegister double_value = temps.AcquireDouble();
        Label allocate, is_untagged;
        __ LoadContextCellState(scratch, value);

        static_assert(ContextCell::State::kConst == 0);
        static_assert(ContextCell::State::kSmi == 1);
        __ CompareInt32AndJumpIf(scratch, ContextCell::kSmi, kGreaterThan,
                                 &is_untagged);
        __ LoadContextCellTaggedValue(value, value);
        __ Jump(*done);

        __ bind(&is_untagged);
        {
          Label check_float64;
          __ CompareInt32AndJumpIf(scratch, ContextCell::kInt32, kNotEqual,
                                   &check_float64);
          __ LoadContextCellInt32Value(scratch, value);
          __ SmiTagInt32AndJumpIfSuccess(value, scratch, *done);
          __ Int32ToDouble(double_value, scratch);
          __ Jump(&allocate, Label::kNear);
          __ bind(&check_float64);
        }
        __ LoadContextCellFloat64Value(double_value, value);

        __ bind(&allocate);
        __ AllocateHeapNumber(node->register_snapshot(), value, double_value);
        __ Jump(*done);
      },
      value, scratch, this, done);

  __ bind(*done);
}

void LoadContextSlotNoCells::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void LoadContextSlotNoCells::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ AssertNotSmi(object);
  if (this->decompresses_tagged_result()) {
    __ LoadTaggedField(ToRegister(result()), object, offset());
  } else {
    __ LoadTaggedFieldWithoutDecompressing(ToRegister(result()), object,
                                           offset());
  }
}

void LoadTaggedFieldByFieldIndex::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  UseAndClobberRegister(IndexInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
  set_double_temporaries_needed(1);
}
void LoadTaggedFieldByFieldIndex::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  Register field_index = ToRegister(IndexInput());
  Register result_reg = ToRegister(result());
  __ AssertNotSmi(object);
  __ AssertSmi(field_index);

  ZoneLabelRef done(masm);

  // For in-object properties, the field_index is encoded as:
  //
  //      field_index = array_index | is_double_bit | smi_tag
  //                  = array_index << (1+kSmiTagBits)
  //                        + is_double_bit << kSmiTagBits
  //
  // The value we want is at the field offset:
  //
  //      (array_index << kTaggedSizeLog2) + JSObject::kHeaderSize
  //
  // We could get field_index from array_index by shifting away the double bit
  // and smi tag, followed by shifting back up again, but this means shifting
  // twice:
  //
  //      ((field_index >> kSmiTagBits >> 1) << kTaggedSizeLog2
  //          + JSObject::kHeaderSize
  //
  // Instead, we can do some rearranging to get the offset with either a single
  // small shift, or no shift at all:
  //
  //      (array_index << kTaggedSizeLog2) + JSObject::kHeaderSize
  //
  //    [Split shift to match array_index component of field_index]
  //    = (
  //        (array_index << 1+kSmiTagBits)) << (kTaggedSizeLog2-1-kSmiTagBits)
  //      ) + JSObject::kHeaderSize
  //
  //    [Substitute in field_index]
  //    = (
  //        (field_index - is_double_bit << kSmiTagBits)
  //           << (kTaggedSizeLog2-1-kSmiTagBits)
  //      ) + JSObject::kHeaderSize
  //
  //    [Fold together the constants]
  //    = (field_index << (kTaggedSizeLog2-1-kSmiTagBits)
  //          + (JSObject::kHeaderSize - (is_double_bit << (kTaggedSizeLog2-1)))
  //
  // Note that this results in:
  //
  //     * No shift when kSmiTagBits == kTaggedSizeLog2 - 1, which is the case
  //       when pointer compression is on.
  //     * A shift of 1 when kSmiTagBits == 1 and kTaggedSizeLog2 == 3, which
  //       is the case when pointer compression is off but Smis are 31 bit.
  //     * A shift of 2 when kSmiTagBits == 0 and kTaggedSizeLog2 == 3, which
  //       is the case when pointer compression is off, Smis are 32 bit, and
  //       the Smi was untagged to int32 already.
  //
  // These shifts are small enough to encode in the load operand.
  //
  // For out-of-object properties, the encoding is:
  //
  //     field_index = (-1 - array_index) | is_double_bit | smi_tag
  //                 = (-1 - array_index) << (1+kSmiTagBits)
  //                       + is_double_bit << kSmiTagBits
  //                 = -array_index << (1+kSmiTagBits)
  //                       - 1 << (1+kSmiTagBits) + is_double_bit << kSmiTagBits
  //                 = -array_index << (1+kSmiTagBits)
  //                       - 2 << kSmiTagBits + is_double_bit << kSmiTagBits
  //                 = -array_index << (1+kSmiTagBits)
  //                       (is_double_bit - 2) << kSmiTagBits
  //
  // The value we want is in the property array at offset:
  //
  //      (array_index << kTaggedSizeLog2) + OFFSET_OF_DATA_START(FixedArray)
  //
  //    [Split shift to match array_index component of field_index]
  //    = (array_index << (1+kSmiTagBits)) << (kTaggedSizeLog2-1-kSmiTagBits)
  //        + OFFSET_OF_DATA_START(FixedArray)
  //
  //    [Substitute in field_index]
  //    = (-field_index - (is_double_bit - 2) << kSmiTagBits)
  //        << (kTaggedSizeLog2-1-kSmiTagBits)
  //        + OFFSET_OF_DATA_START(FixedArray)
  //
  //    [Fold together the constants]
  //    = -field_index << (kTaggedSizeLog2-1-kSmiTagBits)
  //        + OFFSET_OF_DATA_START(FixedArray)
  //        - (is_double_bit - 2) << (kTaggedSizeLog2-1))
  //
  // This allows us to simply negate the field_index register and do a load with
  // otherwise constant offset and the same scale factor as for in-object
  // properties.

  static constexpr int kSmiTagBitsInValue = SmiValuesAre32Bits() ? 0 : 1;
  static_assert(kSmiTagBitsInValue == 32 - kSmiValueSize);
  if (SmiValuesAre32Bits()) {
    __ SmiUntag(field_index);
  }

  static constexpr int scale = 1 << (kTaggedSizeLog2 - 1 - kSmiTagBitsInValue);

  // Check if field is a mutable double field.
  static constexpr int32_t kIsDoubleBitMask = 1 << kSmiTagBitsInValue;
  __ TestInt32AndJumpIfAnySet(
      field_index, kIsDoubleBitMask,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, Register object, Register field_index,
             Register result_reg, RegisterSnapshot register_snapshot,
             ZoneLabelRef done) {
            // The field is a Double field, a.k.a. a mutable HeapNumber.
            static constexpr int kIsDoubleBit = 1;

            // Check if field is in-object or out-of-object. The is_double bit
            // value doesn't matter, since negative values will stay negative.
            Label if_outofobject, loaded_field;
            __ CompareInt32AndJumpIf(field_index, 0, kLessThan,
                                     &if_outofobject);

            // The field is located in the {object} itself.
            {
              // See giant comment above.
              if (SmiValuesAre31Bits() && kTaggedSize != kSystemPointerSize) {
                // We haven't untagged, so we need to sign extend.
                __ SignExtend32To64Bits(field_index, field_index);
              }
              __ LoadTaggedFieldByIndex(
                  result_reg, object, field_index, scale,
                  JSObject::kHeaderSize -
                      (kIsDoubleBit << (kTaggedSizeLog2 - 1)));
              __ Jump(&loaded_field);
            }

            __ bind(&if_outofobject);
            {
              MaglevAssembler::TemporaryRegisterScope temps(masm);
              Register property_array = temps.Acquire();
              // Load the property array.
              __ LoadTaggedField(
                  property_array,
                  FieldMemOperand(object,
                                  offsetof(JSObject, properties_or_hash_)));

              // See giant comment above. No need to sign extend, negate will
              // handle it.
              __ NegateInt32(field_index);
              __ LoadTaggedFieldByIndex(
                  result_reg, property_array, field_index, scale,
                  OFFSET_OF_DATA_START(FixedArray) -
                      ((2 - kIsDoubleBit) << (kTaggedSizeLog2 - 1)));
              __ Jump(&loaded_field);
            }

            __ bind(&loaded_field);
            // We may have transitioned in-place away from double, so check that
            // this is a HeapNumber -- otherwise the load is fine and we don't
            // need to copy anything anyway.
            __ JumpIfSmi(result_reg, *done);
            MaglevAssembler::TemporaryRegisterScope temps(masm);
            Register map = temps.Acquire();
            // Hack: The temporary allocated for `map` might alias the result
            // register. If it does, use the field_index register as a temporary
            // instead (since it's clobbered anyway).
            // TODO(leszeks): Extend the result register's lifetime to overlap
            // the temporaries, so that this alias isn't possible.
            if (map == result_reg) {
              DCHECK_NE(map, field_index);
              map = field_index;
            }
            __ LoadMapForCompare(map, result_reg);
            __ JumpIfNotRoot(map, RootIndex::kHeapNumberMap, *done);
            DoubleRegister double_value = temps.AcquireDouble();
            __ LoadHeapNumberValue(double_value, result_reg);
            __ AllocateHeapNumber(register_snapshot, result_reg, double_value);
            __ Jump(*done);
          },
          object, field_index, result_reg, register_snapshot(), done));

  // The field is a proper Tagged field on {object}. The {field_index} is
  // shifted to the left by one in the code below.
  {
    static constexpr int kIsDoubleBit = 0;

    // Check if field is in-object or out-of-object. The is_double bit value
    // doesn't matter, since negative values will stay negative.
    Label if_outofobject;
    __ CompareInt32AndJumpIf(field_index, 0, kLessThan, &if_outofobject);

    // The field is located in the {object} itself.
    {
      // See giant comment above.
      if (SmiValuesAre31Bits() && kTaggedSize != kSystemPointerSize) {
        // We haven't untagged, so we need to sign extend.
        __ SignExtend32To64Bits(field_index, field_index);
      }
      __ LoadTaggedFieldByIndex(
          result_reg, object, field_index, scale,
          JSObject::kHeaderSize - (kIsDoubleBit << (kTaggedSizeLog2 - 1)));
      __ Jump(*done);
    }

    __ bind(&if_outofobject);
    {
      MaglevAssembler::TemporaryRegisterScope temps(masm);
      Register property_array = temps.Acquire();
      // Load the property array.
      __ LoadTaggedField(
          property_array,
          FieldMemOperand(object, offsetof(JSObject, properties_or_hash_)));

      // See giant comment above. No need to sign extend, negate will handle it.
      __ NegateInt32(field_index);
      __ LoadTaggedFieldByIndex(
          result_reg, property_array, field_index, scale,
          OFFSET_OF_DATA_START(FixedArray) -
              ((2 - kIsDoubleBit) << (kTaggedSizeLog2 - 1)));
      // Fallthrough to `done`.
    }
  }

  __ bind(*done);
}

void LoadFixedArrayElement::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  DefineAsRegister(this);
}
void LoadFixedArrayElement::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  Register result_reg = ToRegister(result());
  if (this->decompresses_tagged_result()) {
    __ LoadFixedArrayElement(result_reg, elements, index);
  } else {
    __ LoadFixedArrayElementWithoutDecompressing(result_reg, elements, index);
  }
}

void LoadFixedDoubleArrayElement::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  DefineAsRegister(this);
}
void LoadFixedDoubleArrayElement::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  DoubleRegister result_reg = ToDoubleRegister(result());
  __ LoadFixedDoubleArrayElement(result_reg, elements, index);
}

void LoadHoleyFixedDoubleArrayElement::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  DefineAsRegister(this);
}
void LoadHoleyFixedDoubleArrayElement::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  DoubleRegister result_reg = ToDoubleRegister(result());
  __ LoadFixedDoubleArrayElement(result_reg, elements, index);
}

template <typename Derived, ValueRepresentation value_input_rep>
void StoreFixedDoubleArrayElementT<
    Derived, value_input_rep>::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  if constexpr (value_input_rep == ValueRepresentation::kHoleyFloat64) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    UseAndClobberRegister(ValueInput());
    this->set_temporaries_needed(1);
    return;
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  } else if (ValueInput().node()->UnwrapAliases()->MayBeHoleOrUndefinedNan()) {
    UseAndClobberRegister(ValueInput());
    return;
  }
  UseRegister(ValueInput());
}
template <typename Derived, ValueRepresentation value_input_rep>
void StoreFixedDoubleArrayElementT<Derived, value_input_rep>::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  DoubleRegister value = ToDoubleRegister(ValueInput());
  if (v8_flags.debug_code) {
    __ AssertObjectType(elements, FIXED_DOUBLE_ARRAY_TYPE,
                        AbortReason::kUnexpectedValue);
    __ CompareInt32AndAssert(index, 0, kUnsignedGreaterThanEqual,
                             AbortReason::kUnexpectedNegativeValue);
  }
  if constexpr (value_input_rep == ValueRepresentation::kHoleyFloat64) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    MaglevAssembler::TemporaryRegisterScope temps(masm);
    Register scratch = temps.Acquire();
    Label done;
    __ JumpIfNotHoleNan(value, scratch, &done);
    __ Move(value, UndefinedNan());
    __ bind(&done);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  } else if (ValueInput().node()->UnwrapAliases()->MayBeHoleOrUndefinedNan()) {
    __ Float64SilenceNan(value);
  }
  __ StoreFixedDoubleArrayElement(elements, index, value);
}

template class StoreFixedDoubleArrayElementT<StoreFixedDoubleArrayElement,
                                             ValueRepresentation::kFloat64>;
template class StoreFixedDoubleArrayElementT<
    StoreFixedHoleyDoubleArrayElement, ValueRepresentation::kHoleyFloat64>;

void StoreFixedDoubleArrayHole::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  set_double_temporaries_needed(1);
}
void StoreFixedDoubleArrayHole::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  if (v8_flags.debug_code) {
    __ AssertObjectType(elements, FIXED_DOUBLE_ARRAY_TYPE,
                        AbortReason::kUnexpectedValue);
    __ CompareInt32AndAssert(index, 0, kUnsignedGreaterThanEqual,
                             AbortReason::kUnexpectedNegativeValue);
  }
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister hole = temps.AcquireDouble();
  __ Move(hole, Float64::hole_nan());
  __ StoreFixedDoubleArrayElement(elements, index, hole);
}

int StoreMap::MaxCallStackArgs() const {
  return NoWriteBarrier() ? 0
                          : WriteBarrierDescriptor::GetStackParameterCount();
}
void StoreMap::SetValueLocationConstraints() {
  if (NoWriteBarrier()) {
    UseRegister(ValueInput());
    if (!MaglevAssembler::kSupportsStoreTaggedConstant) {
      set_temporaries_needed(1);
    }
  } else {
    UseFixed(ValueInput(), WriteBarrierDescriptor::ObjectRegister());
    set_temporaries_needed(1);
  }
}
void StoreMap::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register object = ToRegister(ValueInput());
  if (NoWriteBarrier()) {
    if (MaglevAssembler::kSupportsStoreTaggedConstant) {
      __ StoreTaggedFieldNoWriteBarrier(object, offsetof(HeapObject, map_),
                                        map_.object());
      __ AssertElidedWriteBarrier(object, map_, register_snapshot());
    } else {
      Register value = temps.Acquire();
      __ MoveTagged(value, map_.object());
      __ StoreTaggedFieldNoWriteBarrier(object, offsetof(HeapObject, map_),
                                        value);
      __ AssertElidedWriteBarrier(object, value, register_snapshot());
    }
    return;
  }

  DCHECK_EQ(object, WriteBarrierDescriptor::ObjectRegister());
  Register value = temps.Acquire();
  __ MoveTagged(value, map_.object());
  __ StoreTaggedFieldWithWriteBarrier(
      object, offsetof(HeapObject, map_), value, register_snapshot(),
      MaglevAssembler::kValueIsCompressed, MaglevAssembler::kValueCannotBeSmi);
}

int StoreTaggedFieldWithWriteBarrier::MaxCallStackArgs() const {
  return WriteBarrierDescriptor::GetStackParameterCount();
}
void StoreTaggedFieldWithWriteBarrier::SetValueLocationConstraints() {
  UseFixed(ObjectInput(), WriteBarrierDescriptor::ObjectRegister());
  UseRegister(ValueInput());
}
void StoreTaggedFieldWithWriteBarrier::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  // TODO(leszeks): Consider making this an arbitrary register and push/popping
  // in the deferred path.
  Register object = WriteBarrierDescriptor::ObjectRegister();
  DCHECK_EQ(object, ToRegister(ObjectInput()));
  Register value = ToRegister(ValueInput());

  __ StoreTaggedFieldWithWriteBarrier(
      object, offset(), value, register_snapshot(),
      ValueInput().node()->decompresses_tagged_result()
          ? MaglevAssembler::kValueIsDecompressed
          : MaglevAssembler::kValueIsCompressed,
      value_can_be_smi() ? MaglevAssembler::kValueCanBeSmi
                         : MaglevAssembler::kValueCannotBeSmi);
}

int StoreTrustedPointerFieldWithWriteBarrier::MaxCallStackArgs() const {
  return WriteBarrierDescriptor::GetStackParameterCount();
}
void StoreTrustedPointerFieldWithWriteBarrier::SetValueLocationConstraints() {
  UseFixed(ObjectInput(), WriteBarrierDescriptor::ObjectRegister());
  UseRegister(ValueInput());
}
void StoreTrustedPointerFieldWithWriteBarrier::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
#ifdef V8_ENABLE_SANDBOX
  // TODO(leszeks): Consider making this an arbitrary register and push/popping
  // in the deferred path.
  Register object = WriteBarrierDescriptor::ObjectRegister();
  DCHECK_EQ(object, ToRegister(ObjectInput()));
  Register value = ToRegister(ValueInput());
  __ StoreTrustedPointerFieldWithWriteBarrier(object, offset(), value,
                                              register_snapshot(), tag());
#else
  UNREACHABLE();
#endif
}

namespace {

bool IsSigned(ExternalArrayType element_type) {
  switch (element_type) {
#define TYPED_ARRAY_CASE(Type, type, TYPE, ctype) \
  case kExternal##Type##Array:                    \
    DCHECK(std::is_integral_v<ctype>);            \
    return std::is_signed_v<ctype>;
    TYPED_ARRAYS(TYPED_ARRAY_CASE)
    default:
      UNREACHABLE();
#undef TYPED_ARRAY_CASE
  }
}

}  // namespace

void LoadInt32DataViewElement::SetValueLocationConstraints() {
  // Note: we're not actually using the object input (the DataView itself) since
  // {data_pointer_input} already contains the pointer to the data, but we're
  // still doing a `UseRegister(object_input())` in order to keep the DataView
  // alive.
  UseRegister(ObjectInput());

  UseRegister(DataPointerInput());
  UseRegister(IndexInput());
  if (IsIsLittleEndianInputConstant() ||
      compiler::ExternalArrayElementSize(external_array_type()) == 1) {
    UseAny(IsLittleEndianInput());
  } else {
    UseRegister(IsLittleEndianInput());
  }
  DefineAsRegister(this);
  set_temporaries_needed(1);
}
void LoadInt32DataViewElement::GenerateCode(MaglevAssembler* masm,
                                            const ProcessingState& state) {
  Register data_pointer = ToRegister(DataPointerInput());
  Register index = ToRegister(IndexInput());
  Register result_reg = ToRegister(result());

  int element_size = compiler::ExternalArrayElementSize(external_array_type());
  bool is_signed = IsSigned(external_array_type());

  // We need to make sure we don't clobber is_little_endian_input by writing to
  // the result register.
  Register reg_with_result = result_reg;
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  if (element_size > 1 && !IsIsLittleEndianInputConstant() &&
      result_reg == ToRegister(IsLittleEndianInput())) {
    reg_with_result = temps.Acquire();
  }

  if (is_signed) {
    __ LoadDataViewElement(reg_with_result, data_pointer, index, element_size);
  } else {
    __ LoadUnsignedDataViewElement(reg_with_result, data_pointer, index,
                                   element_size);
  }

  // We ignore little endian argument if type is a byte size.
  if (element_size > 1) {
    if (IsIsLittleEndianInputConstant()) {
      if (FromConstantToBool(masm, IsLittleEndianInput().node()) ==
          V8_TARGET_BIG_ENDIAN_BOOL) {
        DCHECK_EQ(reg_with_result, result_reg);
        if (is_signed) {
          __ ReverseByteOrder(result_reg, element_size);
        } else {
          __ ReverseByteOrderUnsigned(result_reg, element_size);
        }
      }
    } else {
      ZoneLabelRef keep_byte_order(masm), reverse_byte_order(masm);
      DCHECK_NE(reg_with_result, ToRegister(IsLittleEndianInput()));
      __ ToBoolean(
          ToRegister(IsLittleEndianInput()), CheckType::kCheckHeapObject,
          V8_TARGET_BIG_ENDIAN_BOOL ? reverse_byte_order : keep_byte_order,
          V8_TARGET_BIG_ENDIAN_BOOL ? keep_byte_order : reverse_byte_order,
          false);
      __ bind(*reverse_byte_order);
      if (is_signed) {
        __ ReverseByteOrder(reg_with_result, element_size);
      } else {
        __ ReverseByteOrderUnsigned(reg_with_result, element_size);
      }
      __ bind(*keep_byte_order);
      if (reg_with_result != result_reg) {
        __ Move(result_reg, reg_with_result);
      }
    }
  }
}

void LoadUint32DataViewElement::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  UseRegister(DataPointerInput());
  UseRegister(IndexInput());
  if (IsIsLittleEndianInputConstant()) {
    UseAny(IsLittleEndianInput());
  } else {
    UseRegister(IsLittleEndianInput());
  }
  DefineAsRegister(this);
  set_temporaries_needed(1);
}
void LoadUint32DataViewElement::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  Register data_pointer = ToRegister(DataPointerInput());
  Register index = ToRegister(IndexInput());
  Register result_reg = ToRegister(result());

  Register reg_with_result = result_reg;
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  if (!IsIsLittleEndianInputConstant() &&
      result_reg == ToRegister(IsLittleEndianInput())) {
    reg_with_result = temps.Acquire();
  }

  __ LoadUnsignedDataViewElement(reg_with_result, data_pointer, index, 4);

  if (IsIsLittleEndianInputConstant()) {
    if (FromConstantToBool(masm, IsLittleEndianInput().node()) ==
        V8_TARGET_BIG_ENDIAN_BOOL) {
      DCHECK_EQ(reg_with_result, result_reg);
      __ ReverseByteOrderUnsigned(result_reg, 4);
    }
  } else {
    ZoneLabelRef keep_byte_order(masm), reverse_byte_order(masm);
    DCHECK_NE(reg_with_result, ToRegister(IsLittleEndianInput()));
    __ ToBoolean(
        ToRegister(IsLittleEndianInput()), CheckType::kCheckHeapObject,
        V8_TARGET_BIG_ENDIAN_BOOL ? reverse_byte_order : keep_byte_order,
        V8_TARGET_BIG_ENDIAN_BOOL ? keep_byte_order : reverse_byte_order,
        false);
    __ bind(*reverse_byte_order);
    __ ReverseByteOrderUnsigned(reg_with_result, 4);
    __ bind(*keep_byte_order);
    if (reg_with_result != result_reg) {
      __ Move(result_reg, reg_with_result);
    }
  }
}

void StoreInt32DataViewElement::SetValueLocationConstraints() {
  // Note: we're not actually using the object input (the DataView itself) since
  // {data_pointer_input} already contains the pointer to the data, but we're
  // still doing a `UseRegister(object_input())` in order to keep the DataView
  // alive.
  UseRegister(ObjectInput());

  UseRegister(DataPointerInput());
  UseRegister(IndexInput());
  if (compiler::ExternalArrayElementSize(external_array_type()) > 1) {
    UseAndClobberRegister(ValueInput());
  } else {
    UseRegister(ValueInput());
  }
  if (IsIsLittleEndianInputConstant() ||
      compiler::ExternalArrayElementSize(external_array_type()) == 1) {
    UseAny(IsLittleEndianInput());
  } else {
    UseRegister(IsLittleEndianInput());
  }
}
void StoreInt32DataViewElement::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  Register data_pointer = ToRegister(DataPointerInput());
  Register index = ToRegister(IndexInput());
  Register value = ToRegister(ValueInput());

  int element_size = compiler::ExternalArrayElementSize(external_array_type());

  // We ignore little endian argument if type is a byte size.
  if (element_size > 1) {
    if (IsIsLittleEndianInputConstant()) {
      if (FromConstantToBool(masm, IsLittleEndianInput().node()) ==
          V8_TARGET_BIG_ENDIAN_BOOL) {
        __ ReverseByteOrder(value, element_size);
      }
    } else {
      ZoneLabelRef keep_byte_order(masm), reverse_byte_order(masm);
      __ ToBoolean(
          ToRegister(IsLittleEndianInput()), CheckType::kCheckHeapObject,
          V8_TARGET_BIG_ENDIAN_BOOL ? reverse_byte_order : keep_byte_order,
          V8_TARGET_BIG_ENDIAN_BOOL ? keep_byte_order : reverse_byte_order,
          false);
      __ bind(*reverse_byte_order);
      __ ReverseByteOrder(value, element_size);
      __ bind(*keep_byte_order);
    }
  }

  __ StoreDataViewElement(value, data_pointer, index, element_size);
}

void LoadDoubleDataViewElement::SetValueLocationConstraints() {
  // Note: we're not actually using the object input (the DataView itself) since
  // {data_pointer_input} already contains the pointer to the data, but we're
  // still doing a `UseRegister(object_input())` in order to keep the DataView
  // alive.
  UseRegister(ObjectInput());

  UseRegister(DataPointerInput());
  UseRegister(IndexInput());
  if (IsIsLittleEndianInputConstant()) {
    UseAny(IsLittleEndianInput());
  } else {
    UseRegister(IsLittleEndianInput());
  }
  DefineAsRegister(this);
}
void LoadDoubleDataViewElement::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  Register data_pointer = ToRegister(DataPointerInput());
  Register index = ToRegister(IndexInput());
  DoubleRegister result_reg = ToDoubleRegister(result());

  if (IsIsLittleEndianInputConstant()) {
    bool reverse_byte_order =
        FromConstantToBool(masm, IsLittleEndianInput().node()) ==
        V8_TARGET_BIG_ENDIAN_BOOL;
    __ LoadFloatDataViewElement(result_reg, data_pointer, index,
                                external_array_type(), reverse_byte_order);
  } else {
    Label done;
    ZoneLabelRef keep_byte_order(masm), reverse_byte_order(masm);
    // TODO(leszeks): We're likely to be calling this on an existing boolean
    // -- maybe that's a case we should fast-path here and reuse that boolean
    // value?
    __ ToBoolean(
        ToRegister(IsLittleEndianInput()), CheckType::kCheckHeapObject,
        V8_TARGET_BIG_ENDIAN_BOOL ? reverse_byte_order : keep_byte_order,
        V8_TARGET_BIG_ENDIAN_BOOL ? keep_byte_order : reverse_byte_order, true);
    __ bind(*keep_byte_order);
    __ LoadFloatDataViewElement(result_reg, data_pointer, index,
                                external_array_type(),
                                /*reverse_byte_order=*/false);
    __ Jump(&done);
    // We should swap the bytes if big endian.
    __ bind(*reverse_byte_order);
    __ LoadFloatDataViewElement(result_reg, data_pointer, index,
                                external_array_type(),
                                /*reverse_byte_order=*/true);
    __ bind(&done);
  }
}

void StoreDoubleDataViewElement::SetValueLocationConstraints() {
  // Note: we're not actually using the object input (the DataView itself) since
  // {data_pointer_input} already contains the pointer to the data, but we're
  // still doing a `UseRegister(object_input())` in order to keep the DataView
  // alive.
  UseRegister(ObjectInput());

  UseRegister(DataPointerInput());
  UseRegister(IndexInput());
  UseRegister(ValueInput());
  if (IsIsLittleEndianInputConstant()) {
    UseAny(IsLittleEndianInput());
  } else {
    UseRegister(IsLittleEndianInput());
  }
  if (external_array_type() == ExternalArrayType::kExternalFloat16Array) {
    set_temporaries_needed(
        MaglevAssembler::StoreFloat16GeneralTemporaryCount());
    set_double_temporaries_needed(
        MaglevAssembler::StoreFloat16DoubleTemporaryCount());
  }
}
void StoreDoubleDataViewElement::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  Register data_pointer = ToRegister(DataPointerInput());
  Register index = ToRegister(IndexInput());
  DoubleRegister value = ToDoubleRegister(ValueInput());

  if (IsIsLittleEndianInputConstant()) {
    bool reverse_byte_order =
        FromConstantToBool(masm, IsLittleEndianInput().node()) ==
        V8_TARGET_BIG_ENDIAN_BOOL;
    __ StoreFloatDataViewElement(value, data_pointer, index,
                                 external_array_type(), reverse_byte_order);
  } else {
    Label done;
    ZoneLabelRef keep_byte_order(masm), reverse_byte_order(masm);
    // TODO(leszeks): We're likely to be calling this on an existing boolean
    // -- maybe that's a case we should fast-path here and reuse that boolean
    // value?
    __ ToBoolean(
        ToRegister(IsLittleEndianInput()), CheckType::kCheckHeapObject,
        V8_TARGET_BIG_ENDIAN_BOOL ? reverse_byte_order : keep_byte_order,
        V8_TARGET_BIG_ENDIAN_BOOL ? keep_byte_order : reverse_byte_order, true);
    __ bind(*keep_byte_order);
    __ StoreFloatDataViewElement(value, data_pointer, index,
                                 external_array_type(),
                                 /*reverse_byte_order=*/false);
    __ Jump(&done);
    // We should swap the bytes if big endian.
    __ bind(*reverse_byte_order);
    __ StoreFloatDataViewElement(value, data_pointer, index,
                                 external_array_type(),
                                 /*reverse_byte_order=*/true);
    __ bind(&done);
  }
}

void LoadEnumCacheLength::SetValueLocationConstraints() {
  UseRegister(MapInput());
  DefineAsRegister(this);
}
void LoadEnumCacheLength::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register map = ToRegister(MapInput());
  Register result_reg = ToRegister(result());
  __ AssertMap(map);
  __ LoadBitField<Map::Bits3::EnumLengthBits>(
      result_reg, FieldMemOperand(map, offsetof(Map, bit_field3_)));
}

int LoadGlobal::MaxCallStackArgs() const {
  if (typeof_mode() == TypeofMode::kNotInside) {
    using D = CallInterfaceDescriptorFor<Builtin::kLoadGlobalIC>::type;
    return D::GetStackParameterCount();
  } else {
    using D =
        CallInterfaceDescriptorFor<Builtin::kLoadGlobalICInsideTypeof>::type;
    return D::GetStackParameterCount();
  }
}
void LoadGlobal::SetValueLocationConstraints() {
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
}
void LoadGlobal::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
  if (typeof_mode() == TypeofMode::kNotInside) {
    __ CallBuiltin<Builtin::kLoadGlobalIC>(
        ContextInput(),                               // context
        name().object(),                              // name
        TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
        feedback().vector                             // feedback vector
    );
  } else {
    DCHECK_EQ(typeof_mode(), TypeofMode::kInside);
    __ CallBuiltin<Builtin::kLoadGlobalICInsideTypeof>(
        ContextInput(),                               // context
        name().object(),                              // name
        TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
        feedback().vector                             // feedback vector
    );
  }

  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int StoreGlobal::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kStoreGlobalIC>::type;
  return D::GetStackParameterCount();
}
void StoreGlobal::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStoreGlobalIC>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  DefineAsFixed(this, kReturnRegister0);
}
void StoreGlobal::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStoreGlobalIC>(
      ContextInput(),                               // context
      name().object(),                              // name
      ValueInput(),                                 // value
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void CheckValue::SetValueLocationConstraints() { UseRegister(ValueInput()); }
void CheckValue::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
  Register target = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, deoptimize_reason());
  __ CompareTaggedAndJumpIf(target, value().object(), kNotEqual, fail);
}

void CheckValueEqualsInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void CheckValueEqualsInt32::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Register target = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, deoptimize_reason());
  __ CompareInt32AndJumpIf(target, value(), kNotEqual, fail);
}

void CheckValueEqualsString::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStringEqual>::type;
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kLeft));
  RequireSpecificTemporary(D::GetRegisterParameter(D::kLength));
}
void CheckValueEqualsString::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  using D = CallInterfaceDescriptorFor<Builtin::kStringEqual>::type;

  ZoneLabelRef end(masm);
  DCHECK_EQ(D::GetRegisterParameter(D::kLeft), ToRegister(ValueInput()));
  Register target = D::GetRegisterParameter(D::kLeft);
  // Maybe the string is internalized already, do a fast reference check first.
  __ CompareTaggedAndJumpIf(target, value().object(), kEqual, *end,
                            Label::kNear);

  __ EmitEagerDeoptIfSmi(this, target, deoptimize_reason());
  __ JumpIfString(
      target,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, CheckValueEqualsString* node,
             ZoneLabelRef end, DeoptimizeReason deoptimize_reason) {
            Register target = D::GetRegisterParameter(D::kLeft);
            Register string_length = D::GetRegisterParameter(D::kLength);
            __ StringLength(string_length, target);
            Label* fail = __ GetDeoptLabel(node, deoptimize_reason);
            __ CompareInt32AndJumpIf(string_length, node->value().length(),
                                     kNotEqual, fail);
            RegisterSnapshot snapshot = node->register_snapshot();
            {
              SaveRegisterStateForCall save_register_state(masm, snapshot);
              __ CallBuiltin<Builtin::kStringEqual>(
                  node->ValueInput(),      // left
                  node->value().object(),  // right
                  string_length            // length
              );
              save_register_state.DefineSafepoint();
              // Compare before restoring registers, so that the deopt below has
              // the correct register set.
              __ CompareRoot(kReturnRegister0, RootIndex::kTrueValue);
            }
            __ EmitEagerDeoptIf(kNotEqual, deoptimize_reason, node);
            __ Jump(*end);
          },
          this, end, deoptimize_reason()));

  __ EmitEagerDeopt(this, deoptimize_reason());

  __ bind(*end);
}

void CheckDynamicValue::SetValueLocationConstraints() {
  UseRegister(LeftInput());
  UseRegister(RightInput());
}
void CheckDynamicValue::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  Register first = ToRegister(LeftInput());
  Register second = ToRegister(RightInput());
  Label* fail = __ GetDeoptLabel(this, deoptimize_reason());
  __ CompareTaggedAndJumpIf(first, second, kNotEqual, fail);
}

void CheckSmi::SetValueLocationConstraints() { UseRegister(ValueInput()); }
void CheckSmi::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ EmitEagerDeoptIfNotSmi(this, object, DeoptimizeReason::kNotASmi);
}

void CheckHeapObject::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void CheckHeapObject::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kSmi);
}

void CheckSymbol::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
}
void CheckSymbol::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kNotASymbol);
  }
  __ JumpIfNotObjectType(object, SYMBOL_TYPE,
                         __ GetDeoptLabel(this, DeoptimizeReason::kNotASymbol));
}

void CheckInstanceType::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void CheckInstanceType::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kWrongInstanceType);
  }
  if (first_instance_type_ == last_instance_type_) {
    __ JumpIfNotObjectType(
        object, first_instance_type_,
        __ GetDeoptLabel(this, DeoptimizeReason::kWrongInstanceType));
  } else {
    __ JumpIfObjectTypeNotInRange(
        object, first_instance_type_, last_instance_type_,
        __ GetDeoptLabel(this, DeoptimizeReason::kWrongInstanceType));
  }
}

void CheckCacheIndicesNotCleared::SetValueLocationConstraints() {
  UseRegister(EnumIndicesInput());
  UseRegister(CacheLengthInput());
}
void CheckCacheIndicesNotCleared::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  Register indices = ToRegister(EnumIndicesInput());
  Register length = ToRegister(CacheLengthInput());
  __ AssertNotSmi(indices);

  if (v8_flags.debug_code) {
    __ AssertObjectType(indices, FIXED_ARRAY_TYPE,
                        AbortReason::kOperandIsNotAFixedArray);
  }
  Label done;
  // If the cache length is zero, we don't have any indices, so we know this is
  // ok even though the indices are the empty array.
  __ CompareInt32AndJumpIf(length, 0, kEqual, &done);
  // Otherwise, an empty array with non-zero required length is not valid.
  __ JumpIfRoot(indices, RootIndex::kEmptyFixedArray,
                __ GetDeoptLabel(this, DeoptimizeReason::kWrongEnumIndices));
  __ bind(&done);
}

void CheckTypedArrayBounds::SetValueLocationConstraints() {
  UseRegister(IndexInput());
  if (LengthInput().node()->Is<IntPtrConstant>()) {
    UseAny(LengthInput());
    set_temporaries_needed(1);
  } else {
    UseRegister(LengthInput());
  }
}
void CheckTypedArrayBounds::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register index = ToRegister(IndexInput());
  Register length = Register::no_reg();
  if (auto length_constant = LengthInput().node()->TryCast<IntPtrConstant>()) {
    length = temps.Acquire();
    __ Move(length, length_constant->value());
  } else {
    length = ToRegister(LengthInput());
  }
  __ JumpIfInt32IndexOutOfBounds(
      index, length, __ GetDeoptLabel(this, DeoptimizeReason::kOutOfBounds));
}

void CheckInt32Condition::SetValueLocationConstraints() {
  UseRegisterOrImmediate(LeftInput(), RightInput());
}
void CheckInt32Condition::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Label* fail = __ GetDeoptLabel(this, deoptimize_reason());
  __ CompareInt32AndJumpIf(LeftInput(), RightInput(),
                           NegateCondition(ToCondition(condition())), fail);
}

int CheckMaglevType::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kCheckMaglevType>::type;
  return D::GetStackParameterCount();
}

void CheckMaglevType::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kCheckMaglevType>::type;
  UseFixed(ValueInput(), D::GetRegisterParameter(0));
}

void CheckMaglevType::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCheckMaglevType>(ValueInput(),
                                            Smi::FromEnum(expected_type_));
}

int StoreContextSlotWithWriteBarrier::MaxCallStackArgs() const {
  return WriteBarrierDescriptor::GetStackParameterCount();
}

void StoreContextSlotWithWriteBarrier::SetValueLocationConstraints() {
  UseFixed(ContextInput(), WriteBarrierDescriptor::ObjectRegister());
  UseRegister(NewValueInput());
  set_temporaries_needed(2);
  set_double_temporaries_needed(1);
}

void StoreContextSlotWithWriteBarrier::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  using D = CallInterfaceDescriptorFor<Builtin::kDetachContextCell>::type;
  __ RecordComment("StoreContextSlotWithWriteBarrier");
  ZoneLabelRef do_normal_store(masm);
  ZoneLabelRef done(masm);
  // TODO(leszeks): Consider making this an arbitrary register and push/popping
  // in the deferred path.
  Register context = WriteBarrierDescriptor::ObjectRegister();
  Register new_value = ToRegister(NewValueInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  Register old_value = temps.Acquire();
  __ LoadTaggedField(old_value, context, offset());

  __ JumpIfSmi(old_value, *do_normal_store);
  __ CompareMapWithRoot(old_value, RootIndex::kContextCellMap, scratch);
  __ JumpToDeferredIf(
      kEqual,
      [](MaglevAssembler* masm, Register context, Register old_value,
         Register new_value, Register scratch,
         StoreContextSlotWithWriteBarrier* node, ZoneLabelRef do_normal_store,
         ZoneLabelRef done) {
        __ JumpIfRoot(old_value, RootIndex::kUndefinedContextCell,
                      *do_normal_store);
        {
          // Since we compiled without context specialization, we detach the
          // context cells.
          RegisterSnapshot snapshot = node->register_snapshot();
          SaveRegisterStateForCall save_register_state(masm, snapshot);
          if (new_value == D::GetRegisterParameter(D::kTheContext)) {
            // Be sure not to clobber new_value.
            if (context == D::GetRegisterParameter(D::kNewValue)) {
              __ Move(scratch, new_value);
              new_value = scratch;
            } else {
              __ Move(D::GetRegisterParameter(D::kNewValue), new_value);
              new_value = D::GetRegisterParameter(D::kNewValue);
            }
          }
          __ CallBuiltin<Builtin::kDetachContextCell>(context, new_value,
                                                      node->index());
          save_register_state.DefineSafepointWithLazyDeopt(
              node->lazy_deopt_info());
        }
        __ Jump(*done);
      },
      context, old_value, new_value, scratch, this, do_normal_store, done);

  __ bind(*do_normal_store);
  __ StoreTaggedFieldWithWriteBarrier(
      context, offset(), new_value, register_snapshot(),
      NewValueInput().node()->decompresses_tagged_result()
          ? MaglevAssembler::kValueIsDecompressed
          : MaglevAssembler::kValueIsCompressed,
      MaglevAssembler::kValueCanBeSmi);
  __ bind(*done);
}

void StoreSmiContextCell::SetValueLocationConstraints() {
  UseRegister(CellInput());
  UseRegister(ValueInput());
}
void StoreSmiContextCell::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register cell = ToRegister(CellInput());
  Register value = ToRegister(ValueInput());

  __ StoreTaggedFieldNoWriteBarrier(cell, offset(), value);
  __ AssertElidedWriteBarrier(cell, value, register_snapshot());
}

void StoreInt32ContextCell::SetValueLocationConstraints() {
  UseRegister(CellInput());
  UseRegister(ValueInput());
}
void StoreInt32ContextCell::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Register cell = ToRegister(CellInput());
  Register value = ToRegister(ValueInput());

  __ StoreInt32(FieldMemOperand(cell, offset()), value);
}

void StoreFloat64ContextCell::SetValueLocationConstraints() {
  UseRegister(CellInput());
  UseRegister(ValueInput());
}
void StoreFloat64ContextCell::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  Register cell = ToRegister(CellInput());
  DoubleRegister value = ToDoubleRegister(ValueInput());

  __ StoreFloat64(FieldMemOperand(cell, offset()), value);
}

void CheckString::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
}
void CheckString::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kNotAString);
  }
  __ JumpIfNotString(object,
                     __ GetDeoptLabel(this, DeoptimizeReason::kNotAString));
}


void CheckStringOrStringWrapper::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
  set_temporaries_needed(1);
}

void CheckStringOrStringWrapper::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());

  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object,
                           DeoptimizeReason::kNotAStringOrStringWrapper);
  }

  auto deopt =
      __ GetDeoptLabel(this, DeoptimizeReason::kNotAStringOrStringWrapper);
  Label done;

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  __ JumpIfString(object, &done);
  __ JumpIfNotObjectType(object, InstanceType::JS_PRIMITIVE_WRAPPER_TYPE,
                         deopt);
  __ LoadMap(scratch, object);
  __ LoadBitField<Map::Bits2::ElementsKindBits>(
      scratch, FieldMemOperand(scratch, offsetof(Map, bit_field2_)));
  static_assert(FAST_STRING_WRAPPER_ELEMENTS + 1 ==
                SLOW_STRING_WRAPPER_ELEMENTS);
  __ CompareInt32AndJumpIf(scratch, FAST_STRING_WRAPPER_ELEMENTS, kLessThan,
                           deopt);
  __ CompareInt32AndJumpIf(scratch, SLOW_STRING_WRAPPER_ELEMENTS, kGreaterThan,
                           deopt);
  __ Jump(&done);
  __ bind(&done);
}

void CheckStringOrOddball::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
}
void CheckStringOrOddball::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object,
                           DeoptimizeReason::kNotAStringOrOddball);
  }

  Label done;
  __ JumpIfObjectType(object, InstanceType::ODDBALL_TYPE, &done);
  __ JumpIfNotString(
      object, __ GetDeoptLabel(this, DeoptimizeReason::kNotAStringOrOddball));

  __ bind(&done);
}

void CheckDetectableCallable::SetValueLocationConstraints() {
  UseRegister(ReceiverInput());
  set_temporaries_needed(1);
}

void CheckDetectableCallable::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  Register object = ToRegister(ReceiverInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  auto deopt = __ GetDeoptLabel(this, DeoptimizeReason::kNotDetectableReceiver);
  __ JumpIfNotCallable(object, scratch, check_type(), deopt);
  __ JumpIfUndetectable(object, scratch, CheckType::kOmitHeapObjectCheck,
                        deopt);
}

void CheckJSReceiverOrNullOrUndefined::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  set_temporaries_needed(1);
}
void CheckJSReceiverOrNullOrUndefined::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(
        this, object, DeoptimizeReason::kNotAJavaScriptObjectOrNullOrUndefined);
  }

  Label done;
  // Undetectable (document.all) is a JSReceiverOrNullOrUndefined. We already
  // checked for Smis above, so no check needed here.
  __ JumpIfUndetectable(object, scratch, CheckType::kOmitHeapObjectCheck,
                        &done);
  __ JumpIfObjectTypeNotInRange(
      object, FIRST_JS_RECEIVER_TYPE, LAST_JS_RECEIVER_TYPE,
      __ GetDeoptLabel(
          this, DeoptimizeReason::kNotAJavaScriptObjectOrNullOrUndefined));
  __ Jump(&done);
  __ bind(&done);
}

void CheckNotHole::SetValueLocationConstraints() { UseRegister(ObjectInput()); }
void CheckNotHole::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  __ CompareRootAndEmitEagerDeoptIf(ToRegister(ObjectInput()),
                                    RootIndex::kTheHoleValue, kEqual,
                                    DeoptimizeReason::kHole, this);
}

void CheckNotUndefined::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
}
void CheckNotUndefined::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  __ CompareRootAndEmitEagerDeoptIf(ToRegister(ObjectInput()),
                                    RootIndex::kUndefinedValue, kEqual,
                                    DeoptimizeReason::kHoleOrUndefined, this);
}

void CheckHoleyFloat64NotHoleOrUndefined::SetValueLocationConstraints() {
  UseRegister(Float64Input());
  set_temporaries_needed(1);
}
void CheckHoleyFloat64NotHoleOrUndefined::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Label* deopt_label =
      __ GetDeoptLabel(this, DeoptimizeReason::kHoleOrUndefined);
  Register scratch = temps.AcquireScratch();
  DoubleRegister input = ToDoubleRegister(Float64Input());
  __ JumpIfHoleNan(input, scratch, deopt_label, Label::kFar);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  __ JumpIfUndefinedNan(input, scratch, deopt_label, Label::kFar);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
}

void ConvertHoleToUndefined::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  DefineSameAsFirst(this);
}
void ConvertHoleToUndefined::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  Label done;
  DCHECK_EQ(ToRegister(ObjectInput()), ToRegister(result()));
  __ JumpIfNotRoot(ToRegister(ObjectInput()), RootIndex::kTheHoleValue, &done);
  __ LoadRoot(ToRegister(result()), RootIndex::kUndefinedValue);
  __ bind(&done);
}

int ConvertReceiver::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kToObject>::type;
  return D::GetStackParameterCount();
}
void ConvertReceiver::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kToObject>::type;
  static_assert(D::GetRegisterParameter(D::kInput) == kReturnRegister0);
  UseFixed(ReceiverInput(), D::GetRegisterParameter(D::kInput));
  DefineAsFixed(this, kReturnRegister0);
}
void ConvertReceiver::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  Label convert_to_object, done;
  Register receiver = ToRegister(ReceiverInput());
  __ JumpIfSmi(
      receiver, &convert_to_object,
      v8_flags.debug_code ? Label::Distance::kFar : Label::Distance::kNear);

  // If {receiver} is not primitive, no need to move it to {result}, since
  // they share the same register.
  DCHECK_EQ(receiver, ToRegister(result()));
  __ JumpIfJSAnyIsNotPrimitive(receiver, &done);

  compiler::JSHeapBroker* broker = masm->compilation_info()->broker();
  if (mode_ != ConvertReceiverMode::kNotNullOrUndefined) {
    Label convert_global_proxy;
    __ JumpIfRoot(receiver, RootIndex::kUndefinedValue, &convert_global_proxy,
                  Label::Distance::kNear);
    __ JumpIfNotRoot(
        receiver, RootIndex::kNullValue, &convert_to_object,
        v8_flags.debug_code ? Label::Distance::kFar : Label::Distance::kNear);
    __ bind(&convert_global_proxy);
    // Patch receiver to global proxy.
    __ Move(ToRegister(result()),
            native_context_.global_proxy_object(broker).object());
    __ Jump(&done);
  }

  __ bind(&convert_to_object);
  __ CallBuiltin<Builtin::kToObject>(native_context_.object(), ReceiverInput());
  __ bind(&done);
}

int CheckDerivedConstructResult::MaxCallStackArgs() const { return 0; }
void CheckDerivedConstructResult::SetValueLocationConstraints() {
  UseRegister(ConstructResultInput());
  DefineSameAsFirst(this);
}
void CheckDerivedConstructResult::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  Register construct_result = ToRegister(ConstructResultInput());

  DCHECK_EQ(construct_result, ToRegister(result()));

  // If the result is an object (in the ECMA sense), we should get rid
  // of the receiver and use the result; see ECMA-262 section 13.2.2-7
  // on page 74.
  Label done, do_throw;

  __ CompareRoot(construct_result, RootIndex::kUndefinedValue);
  __ Assert(kNotEqual, AbortReason::kUnexpectedValue);

  // If the result is a smi, it is *not* an object in the ECMA sense.
  __ JumpIfSmi(construct_result, &do_throw, Label::Distance::kNear);

  // Check if the type of the result is not an object in the ECMA sense.
  __ JumpIfJSAnyIsNotPrimitive(construct_result, &done, Label::Distance::kNear);

  // Throw away the result of the constructor invocation and use the
  // implicit receiver as the result.
  __ bind(&do_throw);
  __ Jump(__ MakeDeferredCode(
      [](MaglevAssembler* masm, CheckDerivedConstructResult* node) {
        __ Move(kContextRegister, masm->native_context().object());
        __ CallRuntime(Runtime::kThrowConstructorReturnedNonObject);
        masm->DefineExceptionHandlerAndLazyDeoptPoint(node);
        __ Abort(AbortReason::kUnexpectedReturnFromThrow);
      },
      this));

  __ bind(&done);
}

void CheckConstructResult::SetValueLocationConstraints() {
  UseRegister(ConstructResultInput());
  UseRegister(ImplicitReceiverInput());
  DefineSameAsFirst(this);
}
void CheckConstructResult::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register construct_result = ToRegister(ConstructResultInput());
  Register result_reg = ToRegister(result());

  DCHECK_EQ(construct_result, result_reg);

  // If the result is an object (in the ECMA sense), we should get rid
  // of the receiver and use the result; see ECMA-262 section 13.2.2-7
  // on page 74.
  Label done, use_receiver;

  // If the result is undefined, we'll use the implicit receiver.
  __ JumpIfRoot(construct_result, RootIndex::kUndefinedValue, &use_receiver,
                Label::Distance::kNear);

  // If the result is a smi, it is *not* an object in the ECMA sense.
  __ JumpIfSmi(construct_result, &use_receiver, Label::Distance::kNear);

  // Check if the type of the result is not an object in the ECMA sense.
  __ JumpIfJSAnyIsNotPrimitive(construct_result, &done, Label::Distance::kNear);

  // Throw away the result of the constructor invocation and use the
  // implicit receiver as the result.
  __ bind(&use_receiver);
  Register implicit_receiver = ToRegister(ImplicitReceiverInput());
  __ Move(result_reg, implicit_receiver);

  __ bind(&done);
}

int CreateObjectLiteral::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kCreateObjectLiteral)->nargs, 4);
  return 4;
}
void CreateObjectLiteral::SetValueLocationConstraints() {
  DefineAsFixed(this, kReturnRegister0);
}
void CreateObjectLiteral::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCreateObjectFromSlowBoilerplate>(
      masm->native_context().object(),              // context
      feedback().vector,                            // feedback vector
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      boilerplate_descriptor().object(),            // boilerplate descriptor
      Smi::FromInt(flags())                         // flags
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CreateShallowArrayLiteral::MaxCallStackArgs() const {
  using D =
      CallInterfaceDescriptorFor<Builtin::kCreateShallowArrayLiteral>::type;
  return D::GetStackParameterCount();
}
void CreateShallowArrayLiteral::SetValueLocationConstraints() {
  DefineAsFixed(this, kReturnRegister0);
}
void CreateShallowArrayLiteral::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCreateShallowArrayLiteral>(
      masm->native_context().object(),              // context
      feedback().vector,                            // feedback vector
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      constant_elements().object(),                 // constant elements
      Smi::FromInt(flags())                         // flags
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CreateArrayLiteral::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kCreateArrayLiteral)->nargs, 4);
  return 4;
}
void CreateArrayLiteral::SetValueLocationConstraints() {
  DefineAsFixed(this, kReturnRegister0);
}
void CreateArrayLiteral::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCreateArrayFromSlowBoilerplate>(
      masm->native_context().object(),              // context
      feedback().vector,                            // feedback vector
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      constant_elements().object(),                 // boilerplate descriptor
      Smi::FromInt(flags())                         // flags
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CreateShallowObjectLiteral::MaxCallStackArgs() const {
  using D =
      CallInterfaceDescriptorFor<Builtin::kCreateShallowObjectLiteral>::type;
  return D::GetStackParameterCount();
}
void CreateShallowObjectLiteral::SetValueLocationConstraints() {
  DefineAsFixed(this, kReturnRegister0);
}
void CreateShallowObjectLiteral::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCreateShallowObjectLiteral>(
      masm->native_context().object(),              // context
      feedback().vector,                            // feedback vector
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      boilerplate_descriptor().object(),            // desc
      Smi::FromInt(flags())                         // flags
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void Allocation::SetValueLocationConstraints() { DefineAsRegister(this); }

void Allocation::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
  __ Allocate(register_snapshot(), ToRegister(result()), bump_size(),
              reservation_size(), allocation_type());
}

void FoldedAllocation::SetValueLocationConstraints() { DefineAsRegister(this); }

void FoldedAllocation::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  __ AllocateFolded(ToRegister(result()), bump_size(), allocation_type());
}

int CreateClosure::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kNewClosure)->nargs, 2);
  return 2;
}
void CreateClosure::SetValueLocationConstraints() {
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
}
void CreateClosure::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  __ Push(shared_function_info().object(), feedback_cell().object());
  __ CallRuntime(Runtime::kNewClosure);
}

int FastCreateClosure::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kFastNewClosure>::type;
  return D::GetStackParameterCount();
}
void FastCreateClosure::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kFastNewClosure>::type;
  static_assert(D::HasContextParameter());
  UseFixed(ContextInput(), D::ContextRegister());
  DefineAsFixed(this, kReturnRegister0);
}
void FastCreateClosure::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  __ CallBuiltin<Builtin::kFastNewClosure>(
      ContextInput(),                   // context
      shared_function_info().object(),  // shared function info
      feedback_cell().object()          // feedback cell
  );
  masm->DefineLazyDeoptPoint(lazy_deopt_info());
}
int CreateFunctionContext::MaxCallStackArgs() const {
  if (scope_type() == FUNCTION_SCOPE) {
    using D = CallInterfaceDescriptorFor<
        Builtin::kFastNewFunctionContextFunction>::type;
    return D::GetStackParameterCount();
  } else {
    using D =
        CallInterfaceDescriptorFor<Builtin::kFastNewFunctionContextEval>::type;
    return D::GetStackParameterCount();
  }
}
void CreateFunctionContext::SetValueLocationConstraints() {
  DCHECK_LE(slot_count(),
            static_cast<uint32_t>(
                ConstructorBuiltins::MaximumFunctionContextSlots()));
  if (scope_type() == FUNCTION_SCOPE) {
    using D = CallInterfaceDescriptorFor<
        Builtin::kFastNewFunctionContextFunction>::type;
    static_assert(D::HasContextParameter());
    UseFixed(ContextInput(), D::ContextRegister());
  } else {
    DCHECK_EQ(scope_type(), ScopeType::EVAL_SCOPE);
    using D =
        CallInterfaceDescriptorFor<Builtin::kFastNewFunctionContextEval>::type;
    static_assert(D::HasContextParameter());
    UseFixed(ContextInput(), D::ContextRegister());
  }
  DefineAsFixed(this, kReturnRegister0);
}
void CreateFunctionContext::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  if (scope_type() == FUNCTION_SCOPE) {
    __ CallBuiltin<Builtin::kFastNewFunctionContextFunction>(
        ContextInput(),         // context
        scope_info().object(),  // scope info
        slot_count()            // slots
    );
  } else {
    __ CallBuiltin<Builtin::kFastNewFunctionContextEval>(
        ContextInput(),         // context
        scope_info().object(),  // scope info
        slot_count()            // slots
    );
  }
  masm->DefineLazyDeoptPoint(lazy_deopt_info());
}

int CreateRegExpLiteral::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kCreateRegExpLiteral>::type;
  return D::GetStackParameterCount();
}
void CreateRegExpLiteral::SetValueLocationConstraints() {
  DefineAsFixed(this, kReturnRegister0);
}
void CreateRegExpLiteral::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCreateRegExpLiteral>(
      masm->native_context().object(),              // context
      feedback().vector,                            // feedback vector
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      pattern().object(),                           // pattern
      Smi::FromInt(flags())                         // flags
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int GetTemplateObject::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kGetTemplateObject>::type;
  return D::GetStackParameterCount();
}
void GetTemplateObject::SetValueLocationConstraints() {
  using D = GetTemplateObjectDescriptor;
  UseFixed(DescriptionInput(), D::GetRegisterParameter(D::kDescription));
  DefineAsFixed(this, kReturnRegister0);
}
void GetTemplateObject::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  __ CallBuiltin<Builtin::kGetTemplateObject>(
      masm->native_context().object(),  // context
      shared_function_info_.object(),   // shared function info
      DescriptionInput(),               // description
      feedback().index(),               // feedback slot
      feedback().vector                 // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int HasInPrototypeChain::MaxCallStackArgs() const {
  DCHECK_EQ(2, Runtime::FunctionForId(Runtime::kHasInPrototypeChain)->nargs);
  return 2;
}
void HasInPrototypeChain::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  UseRegister(PrototypeInput());
  DefineAsRegister(this);
  set_temporaries_needed(2);
}
void HasInPrototypeChain::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register object_reg = ToRegister(ObjectInput());
  Register prototype_reg = ToRegister(PrototypeInput());
  Register result_reg = ToRegister(result());

  Label return_false, return_true;
  ZoneLabelRef done(masm);

  __ JumpIfSmi(object_reg, &return_false,
               v8_flags.debug_code ? Label::kFar : Label::kNear);

  // Loop through the prototype chain looking for the {prototype}.
  Register map = temps.Acquire();
  __ LoadMap(map, object_reg);
  Label loop;
  {
    __ bind(&loop);
    Register scratch = temps.Acquire();
    // Check if we can determine the prototype directly from the {object_map}.
    ZoneLabelRef if_objectisdirect(masm);
    Register instance_type = scratch;
    Condition jump_cond = __ CompareInstanceTypeRange(
        map, instance_type, FIRST_TYPE, LAST_SPECIAL_RECEIVER_TYPE);
    __ JumpToDeferredIf(
        jump_cond,
        [](MaglevAssembler* masm, RegisterSnapshot snapshot,
           Register object_reg, Register prototype_reg, Register map,
           Register instance_type, Register result_reg,
           HasInPrototypeChain* node, ZoneLabelRef if_objectisdirect,
           ZoneLabelRef done) {
          Label return_runtime;
          // The {object_map} is a special receiver map or a primitive map,
          // check if we need to use the if_objectisspecial path in the runtime.
          __ JumpIfEqual(instance_type, JS_PROXY_TYPE, &return_runtime);

          int mask = Map::Bits1::HasNamedInterceptorBit::kMask |
                     Map::Bits1::IsAccessCheckNeededBit::kMask;
          __ TestUint8AndJumpIfAllClear(
              FieldMemOperand(map, offsetof(Map, bit_field_)), mask,
              *if_objectisdirect);

          __ bind(&return_runtime);
          {
            snapshot.live_registers.clear(result_reg);
            SaveRegisterStateForCall save_register_state(masm, snapshot);
            __ Push(object_reg, prototype_reg);
            __ Move(kContextRegister, masm->native_context().object());
            __ CallRuntime(Runtime::kHasInPrototypeChain, 2);
            masm->DefineExceptionHandlerPoint(node);
            save_register_state.DefineSafepointWithLazyDeopt(
                node->lazy_deopt_info());
            __ Move(result_reg, kReturnRegister0);
          }
          __ Jump(*done);
        },
        register_snapshot(), object_reg, prototype_reg, map, instance_type,
        result_reg, this, if_objectisdirect, done);
    instance_type = Register::no_reg();

    __ bind(*if_objectisdirect);
    // Check the current {object} prototype.
    Register object_prototype = scratch;
    __ LoadTaggedField(object_prototype, map, offsetof(Map, prototype_));
    __ JumpIfRoot(object_prototype, RootIndex::kNullValue, &return_false,
                  v8_flags.debug_code ? Label::kFar : Label::kNear);
    __ CompareTaggedAndJumpIf(object_prototype, prototype_reg, kEqual,
                              &return_true, Label::kNear);

    // Continue with the prototype.
    __ AssertNotSmi(object_prototype);
    __ LoadMap(map, object_prototype);
    __ Jump(&loop);
  }

  __ bind(&return_true);
  __ LoadRoot(result_reg, RootIndex::kTrueValue);
  __ Jump(*done, Label::kNear);

  __ bind(&return_false);
  __ LoadRoot(result_reg, RootIndex::kFalseValue);
  __ bind(*done);
}

int MajorGCForCompilerTesting::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kMajorGCForCompilerTesting)->nargs,
            0);
  return 0;
}
void MajorGCForCompilerTesting::SetValueLocationConstraints() {}
void MajorGCForCompilerTesting::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  __ Move(kContextRegister, 0);
  __ CallRuntime(Runtime::kMajorGCForCompilerTesting, 0);
}

void DebugBreak::SetValueLocationConstraints() {}
void DebugBreak::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
  __ DebugBreak();
}

void Retain::SetValueLocationConstraints() {
  // For non-constant values, UseAny extends the input's live range up to this
  // node so safepoints keep it alive across GC without emitting code here.
  UseAny(ValueInput());
}
void Retain::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  // UseAny does not keep constants alive (they have no register/stack-slot
  // safepoint entries), so retain HeapConstants on the code object directly.
  if (HeapConstant* constant = ValueInput().node()->TryCast<HeapConstant>()) {
    masm->code_gen_state()->Retain(constant->object().object());
  }
}

int Abort::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kAbort)->nargs, 1);
  return 1;
}
void Abort::SetValueLocationConstraints() {}
void Abort::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  __ Push(Smi::FromInt(static_cast<int>(reason())));
  __ Move(kContextRegister, Context::kNoContext);
  __ CallRuntime(Runtime::kAbort, 1);
  __ Trap();
}

void Trap::SetValueLocationConstraints() {}
void Trap::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  __ Trap();
}

void LogicalNot::SetValueLocationConstraints() {
  UseAny(ValueInput());
  DefineAsRegister(this);
}
void LogicalNot::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
  if (std::optional<bool> is_true =
          __ TryEvaluateIsRootConstant(ValueInput(), RootIndex::kTrueValue)) {
    if (is_true.value()) {
      __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);
      return;
    }
    if (v8_flags.debug_code) {
      std::optional<bool> is_false =
          __ TryEvaluateIsRootConstant(ValueInput(), RootIndex::kFalseValue);
      if (!is_false.value()) {
        __ Abort(AbortReason::kUnexpectedValue);
        return;
      }
    }
    __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
    return;
  }

  if (v8_flags.debug_code) {
    // LogicalNot expects either TrueValue or FalseValue.
    Label next;
    __ JumpIf(__ IsRootConstant(ValueInput(), RootIndex::kFalseValue), &next);
    __ JumpIf(__ IsRootConstant(ValueInput(), RootIndex::kTrueValue), &next);
    __ Abort(AbortReason::kUnexpectedValue);
    __ bind(&next);
  }

  Label return_false, done;
  __ JumpIf(__ IsRootConstant(ValueInput(), RootIndex::kTrueValue),
            &return_false);
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ Jump(&done);

  __ bind(&return_false);
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);

  __ bind(&done);
}

int LoadNamedGeneric::MaxCallStackArgs() const {
  return LoadWithVectorDescriptor::GetStackParameterCount();
}
void LoadNamedGeneric::SetValueLocationConstraints() {
  using D = LoadWithVectorDescriptor;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  DefineAsFixed(this, kReturnRegister0);
}
void LoadNamedGeneric::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  __ CallBuiltin<Builtin::kLoadIC>(
      ContextInput(),                               // context
      ObjectInput(),                                // receiver
      name().object(),                              // name
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int LoadNamedFromSuperGeneric::MaxCallStackArgs() const {
  return LoadWithReceiverAndVectorDescriptor::GetStackParameterCount();
}
void LoadNamedFromSuperGeneric::SetValueLocationConstraints() {
  using D = LoadWithReceiverAndVectorDescriptor;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ReceiverInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(LookupStartObjectInput(),
           D::GetRegisterParameter(D::kLookupStartObject));
  DefineAsFixed(this, kReturnRegister0);
}
void LoadNamedFromSuperGeneric::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  __ CallBuiltin<Builtin::kLoadSuperIC>(
      ContextInput(),                               // context
      ReceiverInput(),                              // receiver
      LookupStartObjectInput(),                     // lookup start object
      name().object(),                              // name
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int LoadDictionaryField::MaxCallStackArgs() const {
  return is_super()
             ? LoadWithReceiverAndVectorDescriptor::GetStackParameterCount()
             : LoadWithVectorDescriptor::GetStackParameterCount();
}
void LoadDictionaryField::SetValueLocationConstraints() {
  UseFixed(ContextInput(), kContextRegister);
  if (is_super()) {
    using D = LoadWithReceiverAndVectorDescriptor;
    UseFixed(ReceiverInput(), D::GetRegisterParameter(D::kReceiver));
    UseFixed(ObjectInput(), D::GetRegisterParameter(D::kLookupStartObject));
  } else {
#if !defined(V8_TARGET_ARCH_X64) && !defined(V8_TARGET_ARCH_ARM64) && \
    !defined(V8_TARGET_ARCH_LOONG64)
    UseFixed(ObjectInput(), LoadDescriptor::ReceiverRegister());
    UseAny(ReceiverInput());
#else
    UseRegister(ObjectInput());
    UseRegister(ReceiverInput());
#endif
  }
  DefineAsRegister(this);
}

#if !defined(V8_TARGET_ARCH_X64) && !defined(V8_TARGET_ARCH_ARM64) && \
    !defined(V8_TARGET_ARCH_LOONG64)
void LoadDictionaryField::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  if (is_super()) {
    __ CallBuiltin<Builtin::kLoadSuperIC>(
        ContextInput(), ReceiverInput(), ObjectInput(), name().object(),
        TaggedIndex::FromIntptr(feedback().index()), feedback().vector);
  } else {
    __ CallBuiltin<Builtin::kLoadIC>(
        ContextInput(), ObjectInput(), name().object(),
        TaggedIndex::FromIntptr(feedback().index()), feedback().vector);
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);

  __ Move(ToRegister(result()), kReturnRegister0);
}
#endif

int SetNamedGeneric::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kStoreIC>::type;
  return D::GetStackParameterCount();
}
void SetNamedGeneric::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStoreIC>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  DefineAsFixed(this, kReturnRegister0);
}
void SetNamedGeneric::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStoreIC>(
      ContextInput(),                               // context
      ObjectInput(),                                // receiver
      name().object(),                              // name
      ValueInput(),                                 // value
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int DefineNamedOwnGeneric::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kDefineNamedOwnIC>::type;
  static_assert(
      std::is_same_v<D, CallInterfaceDescriptorFor<
                            Builtin::kDefineNamedOwnInLiteralIC>::type>);
  return D::GetStackParameterCount();
}
void DefineNamedOwnGeneric::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kDefineNamedOwnIC>::type;
  static_assert(
      std::is_same_v<D, CallInterfaceDescriptorFor<
                            Builtin::kDefineNamedOwnInLiteralIC>::type>);
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  DefineAsFixed(this, kReturnRegister0);
}
void DefineNamedOwnGeneric::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  if (in_literal()) {
    __ CallBuiltin<Builtin::kDefineNamedOwnInLiteralIC>(
        ContextInput(),                               // context
        ObjectInput(),                                // receiver
        name().object(),                              // name
        ValueInput(),                                 // value
        TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
        feedback().vector                             // feedback vector
    );
  } else {
    __ CallBuiltin<Builtin::kDefineNamedOwnIC>(
        ContextInput(),                               // context
        ObjectInput(),                                // receiver
        name().object(),                              // name
        ValueInput(),                                 // value
        TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
        feedback().vector                             // feedback vector
    );
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void UpdateJSArrayLength::SetValueLocationConstraints() {
  UseRegister(LengthInput());
  UseRegister(ObjectInput());
  UseAndClobberRegister(IndexInput());
  DefineSameAsFirst(this);
}

void UpdateJSArrayLength::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register length = ToRegister(LengthInput());
  Register object = ToRegister(ObjectInput());
  Register index = ToRegister(IndexInput());
  DCHECK_EQ(length, ToRegister(result()));

  Label done, tag_length;
  if (v8_flags.debug_code) {
    __ AssertObjectType(object, JS_ARRAY_TYPE, AbortReason::kUnexpectedValue);
    static_assert(Internals::IsValidSmi(FixedArray::kMaxLength),
                  "MaxLength not a Smi");
    __ CompareInt32AndAssert(index, FixedArray::kMaxLength, kUnsignedLessThan,
                             AbortReason::kUnexpectedValue);
  }
  __ CompareInt32AndJumpIf(index, length, kUnsignedLessThan, &tag_length,
                           Label::kNear);
  __ IncrementInt32(index);  // This cannot overflow.
  __ SmiTag(length, index);
  __ StoreTaggedSignedField(object, offsetof(JSArray, length_), length);
  __ Jump(&done, Label::kNear);
  __ bind(&tag_length);
  __ SmiTag(length);
  __ bind(&done);
}

void EnsureWritableFastElements::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(ObjectInput());
  set_temporaries_needed(1);
  DefineSameAsFirst(this);
}
void EnsureWritableFastElements::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  Register elements = ToRegister(ElementsInput());
  DCHECK_EQ(elements, ToRegister(result()));
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  __ EnsureWritableFastElements(register_snapshot(), elements, object, scratch);
}

void MaybeGrowFastElements::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(ObjectInput());
  UseRegister(IndexInput());
  UseRegister(ElementsLengthInput());
  if (IsSmiOrObjectElementsKind(elements_kind())) {
    set_temporaries_needed(1);
  }
  DefineSameAsFirst(this);
}
void MaybeGrowFastElements::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register object = ToRegister(ObjectInput());
  Register index = ToRegister(IndexInput());
  Register elements_length = ToRegister(ElementsLengthInput());
  DCHECK_EQ(elements, ToRegister(result()));
  DCHECK_NE(elements, object);

  ZoneLabelRef done(masm);

  __ CompareInt32AndJumpIf(
      index, elements_length, kUnsignedGreaterThanEqual,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, ZoneLabelRef done, Register object,
             Register index, Register result_reg, MaybeGrowFastElements* node) {
            {
              RegisterSnapshot snapshot = node->register_snapshot();
              snapshot.live_registers.clear(result_reg);
              snapshot.live_tagged_registers.clear(result_reg);
              SaveRegisterStateForCall save_register_state(masm, snapshot);
              using D = GrowArrayElementsDescriptor;
              if (index == D::GetRegisterParameter(D::kObject)) {
                // That implies that the first parameter move will clobber the
                // index value. So we use the result register as temporary.
                // TODO(leszeks): Use parallel moves to resolve cases like this.
                __ SmiTag(result_reg, index);
                index = result_reg;
              } else {
                __ SmiTag(index);
              }
              if (IsDoubleElementsKind(node->elements_kind())) {
                __ CallBuiltin<Builtin::kGrowFastDoubleElements>(object, index);
              } else {
                __ CallBuiltin<Builtin::kGrowFastSmiOrObjectElements>(object,
                                                                      index);
              }
              save_register_state.DefineSafepoint();
              __ Move(result_reg, kReturnRegister0);
            }
            __ EmitEagerDeoptIfSmi(node, result_reg,
                                   DeoptimizeReason::kCouldNotGrowElements);
            __ Jump(*done);
          },
          done, object, index, elements, this));

  __ bind(*done);
}

void ExtendPropertiesBackingStore::SetValueLocationConstraints() {
  UseRegister(PropertyArrayInput());
  UseRegister(ObjectInput());
  DefineAsRegister(this);
  set_temporaries_needed(2);
}

void ExtendPropertiesBackingStore::GenerateCode(MaglevAssembler* masm,
                                                const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  Register old_property_array = ToRegister(PropertyArrayInput());
  Register result_reg = ToRegister(result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register new_property_array =
      result_reg == object || result_reg == old_property_array ? temps.Acquire()
                                                               : result_reg;
  Register scratch = temps.Acquire();
  DCHECK(!AreAliased(object, old_property_array, new_property_array, scratch));

  int new_length = old_length_ + JSObject::kFieldsAdded;

  // Allocate new PropertyArray.
  {
    RegisterSnapshot snapshot = register_snapshot();
    // old_property_array needs to be live, since we'll read data from it.
    // Object needs to be live, since we write the new property array into it.
    snapshot.live_registers.set(object);
    snapshot.live_registers.set(old_property_array);
    snapshot.live_tagged_registers.set(object);
    snapshot.live_tagged_registers.set(old_property_array);

    Register size_in_bytes = scratch;
    __ Move(size_in_bytes, PropertyArray::SizeFor(new_length));
    __ Allocate(snapshot, new_property_array, size_in_bytes,
                AllocationType::kYoung);
    __ SetMapAsRoot(new_property_array, RootIndex::kPropertyArrayMap);
  }

  // Copy existing properties over.
  {
    RegisterSnapshot snapshot = register_snapshot();
    snapshot.live_registers.set(object);
    snapshot.live_registers.set(old_property_array);
    snapshot.live_registers.set(new_property_array);
    snapshot.live_tagged_registers.set(object);
    snapshot.live_tagged_registers.set(old_property_array);
    snapshot.live_tagged_registers.set(new_property_array);

    for (int i = 0; i < old_length_; ++i) {
      __ LoadTaggedFieldWithoutDecompressing(
          scratch, old_property_array, PropertyArray::OffsetOfElementAt(i));

      __ StoreTaggedFieldWithWriteBarrier(
          new_property_array, PropertyArray::OffsetOfElementAt(i), scratch,
          snapshot, MaglevAssembler::kValueIsCompressed,
          MaglevAssembler::kValueCanBeSmi);
    }
  }

  // Initialize new properties to undefined.
  __ LoadRoot(scratch, RootIndex::kUndefinedValue);
  for (int i = 0; i < JSObject::kFieldsAdded; ++i) {
    __ StoreTaggedFieldNoWriteBarrier(
        new_property_array, PropertyArray::OffsetOfElementAt(old_length_ + i),
        scratch);
  }

  // Read the hash.
  if (old_length_ == 0) {
    // The object might still have a hash, stored in properties_or_hash. If
    // properties_or_hash is a SMI, then it's the hash. It can also be an empty
    // PropertyArray.
    __ LoadTaggedField(scratch, object,
                       offsetof(JSObject, properties_or_hash_));

    Label done;
    __ JumpIfSmi(scratch, &done);

    __ Move(scratch, PropertyArray::kNoHashSentinel);

    __ bind(&done);
    __ SmiUntag(scratch);
    __ ShiftLeft(scratch, PropertyArray::HashField::kShift);
  } else {
    __ LoadTaggedField(scratch, old_property_array,
                       offsetof(PropertyArray, length_and_hash_));
    __ SmiUntag(scratch);
    __ AndInt32(scratch, PropertyArray::HashField::kMask);
  }

  // Add the new length and write the length-and-hash field.
  static_assert(PropertyArray::LengthField::kShift == 0);
  __ OrInt32(scratch, new_length);

  __ UncheckedSmiTagInt32(scratch, scratch);
  __ StoreTaggedFieldNoWriteBarrier(
      new_property_array, offsetof(PropertyArray, length_and_hash_), scratch);

  {
    RegisterSnapshot snapshot = register_snapshot();
    // new_property_array needs to be live since we'll return it.
    snapshot.live_registers.set(new_property_array);
    snapshot.live_tagged_registers.set(new_property_array);

    __ StoreTaggedFieldWithWriteBarrier(
        object, offsetof(JSObject, properties_or_hash_), new_property_array,
        snapshot, MaglevAssembler::kValueIsDecompressed,
        MaglevAssembler::kValueCannotBeSmi);
  }
  if (result_reg != new_property_array) {
    __ Move(result_reg, new_property_array);
  }
}

int SetKeyedGeneric::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kKeyedStoreIC>::type;
  return D::GetStackParameterCount();
}
void SetKeyedGeneric::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kKeyedStoreIC>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(KeyInput(), D::GetRegisterParameter(D::kName));
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  DefineAsFixed(this, kReturnRegister0);
}
void SetKeyedGeneric::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  __ CallBuiltin<Builtin::kKeyedStoreIC>(
      ContextInput(),                               // context
      ObjectInput(),                                // receiver
      KeyInput(),                                   // name
      ValueInput(),                                 // value
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int DefineKeyedOwnGeneric::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kDefineKeyedOwnIC>::type;
  return D::GetStackParameterCount();
}
void DefineKeyedOwnGeneric::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kDefineKeyedOwnIC>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(KeyInput(), D::GetRegisterParameter(D::kName));
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  UseFixed(FlagsInput(), D::GetRegisterParameter(D::kFlags));
  DefineAsFixed(this, kReturnRegister0);
}
void DefineKeyedOwnGeneric::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ CallBuiltin<Builtin::kDefineKeyedOwnIC>(
      ContextInput(),                               // context
      ObjectInput(),                                // receiver
      KeyInput(),                                   // name
      ValueInput(),                                 // value
      FlagsInput(),                                 // flags
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int StoreInArrayLiteralGeneric::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kStoreInArrayLiteralIC>::type;
  return D::GetStackParameterCount();
}
void StoreInArrayLiteralGeneric::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStoreInArrayLiteralIC>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(NameInput(), D::GetRegisterParameter(D::kName));
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
  DefineAsFixed(this, kReturnRegister0);
}
void StoreInArrayLiteralGeneric::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStoreInArrayLiteralIC>(
      ContextInput(),                               // context
      ObjectInput(),                                // receiver
      NameInput(),                                  // name
      ValueInput(),                                 // value
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void GeneratorRestoreRegister::SetValueLocationConstraints() {
  UseRegister(ArrayInput());
  UseRegister(StaleInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
}
void GeneratorRestoreRegister::GenerateCode(MaglevAssembler* masm,
                                            const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register temp = temps.Acquire();
  Register array = ToRegister(ArrayInput());
  Register stale = ToRegister(StaleInput());
  Register result_reg = ToRegister(result());

  // Either input and the output can alias; if that happens we use a temporary
  // register and a move at the end.
  Register value =
      (array == result_reg || stale == result_reg) ? temp : result_reg;

  // Loads the current value in the generator register file.
  __ LoadTaggedField(value, array, FixedArray::OffsetOfElementAt(index()));

  // And trashs it with StaleRegisterConstant.
  DCHECK(StaleInput().node()->Is<RootConstant>());
  __ StoreTaggedFieldNoWriteBarrier(
      array, FixedArray::OffsetOfElementAt(index()), stale);

  if (value != result_reg) {
    __ Move(result_reg, value);
  }
}

bool GeneratorStore::store_context() const {
  const RootConstant* constant = ContextInput().node()->TryCast<RootConstant>();
  return constant == nullptr || constant->index() != RootIndex::kOptimizedOut;
}

int GeneratorStore::MaxCallStackArgs() const {
  return WriteBarrierDescriptor::GetStackParameterCount();
}
void GeneratorStore::SetValueLocationConstraints() {
  UseAny(ContextInput());
  UseRegister(GeneratorInput());
  for (int i = 0; i < num_parameters_and_registers(); i++) {
    UseAny(parameters_and_registers(i));
  }
  RequireSpecificTemporary(WriteBarrierDescriptor::ObjectRegister());
  RequireSpecificTemporary(WriteBarrierDescriptor::SlotAddressRegister());
}
void GeneratorStore::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  Register generator = ToRegister(GeneratorInput());
  Register array = WriteBarrierDescriptor::ObjectRegister();
  __ LoadTaggedField(array, generator,
                     offsetof(JSGeneratorObject, parameters_and_registers_));

  RegisterSnapshot register_snapshot_during_store = register_snapshot();
  // Include the array and generator registers in the register snapshot while
  // storing parameters and registers, to avoid the write barrier clobbering
  // them.
  register_snapshot_during_store.live_registers.set(array);
  register_snapshot_during_store.live_tagged_registers.set(array);
  register_snapshot_during_store.live_registers.set(generator);
  register_snapshot_during_store.live_tagged_registers.set(generator);
  for (int i = 0; i < num_parameters_and_registers(); i++) {
    // Use WriteBarrierDescriptor::SlotAddressRegister() as the temporary for
    // the value -- it'll be clobbered by StoreTaggedFieldWithWriteBarrier since
    // it's not in the register snapshot, but that's ok, and a clobberable value
    // register lets the write barrier emit slightly better code.
    Input ValueInput = parameters_and_registers(i);
    if (RootConstant* constant = ValueInput.node()->TryCast<RootConstant>();
        constant && constant->index() == RootIndex::kOptimizedOut) {
      continue;
    }
    Register value = __ FromAnyToRegister(
        ValueInput, WriteBarrierDescriptor::SlotAddressRegister());
    // Include the value register in the live set, in case it is used by future
    // inputs.
    register_snapshot_during_store.live_registers.set(value);
    register_snapshot_during_store.live_tagged_registers.set(value);
    __ StoreTaggedFieldWithWriteBarrier(
        array, FixedArray::OffsetOfElementAt(i), value,
        register_snapshot_during_store,
        ValueInput.node()->decompresses_tagged_result()
            ? MaglevAssembler::kValueIsDecompressed
            : MaglevAssembler::kValueIsCompressed,
        MaglevAssembler::kValueCanBeSmi);
  }

  __ StoreTaggedSignedField(generator,
                            offsetof(JSGeneratorObject, continuation_),
                            Smi::FromInt(suspend_id()));

  if (store_context()) {
    // Use WriteBarrierDescriptor::SlotAddressRegister() as the scratch
    // register, see comment above. At this point we no longer need to preserve
    // the array or generator registers, so use the original register snapshot.
    Register context = __ FromAnyToRegister(
        ContextInput(), WriteBarrierDescriptor::SlotAddressRegister());
    __ StoreTaggedFieldWithWriteBarrier(
        generator, offsetof(JSGeneratorObject, context_), context,
        register_snapshot(),
        ContextInput().node()->decompresses_tagged_result()
            ? MaglevAssembler::kValueIsDecompressed
            : MaglevAssembler::kValueIsCompressed,
        MaglevAssembler::kValueCannotBeSmi);
  }
}

int GetKeyedGeneric::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kKeyedLoadIC>::type;
  return D::GetStackParameterCount();
}
void GetKeyedGeneric::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kKeyedLoadIC>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kReceiver));
  UseFixed(KeyInput(), D::GetRegisterParameter(D::kName));
  DefineAsFixed(this, kReturnRegister0);
}
void GetKeyedGeneric::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  __ CallBuiltin<Builtin::kKeyedLoadIC>(
      ContextInput(),                               // context
      ObjectInput(),                                // receiver
      KeyInput(),                                   // name
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector                             // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void Int32ToNumber::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Int32ToNumber::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  Register object = ToRegister(result());
  Register value = ToRegister(ValueInput());
  ZoneLabelRef done(masm);
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  // Object is not allowed to alias value, because SmiTagInt32AndJumpIfFail will
  // clobber `object` even if the tagging fails, and we don't want it to clobber
  // `value`.
  bool input_output_alias = (object == value);
  Register res = object;
  if (input_output_alias) {
    res = temps.AcquireScratch();
  }

  auto allocate_heap_number = __ MakeDeferredCode(
      [](MaglevAssembler* masm, Register object, Register value,
         Register scratch, ZoneLabelRef done, Int32ToNumber* node) {
        MaglevAssembler::TemporaryRegisterScope temps(masm);
        // AllocateHeapNumber needs a scratch register, and the res scratch
        // register isn't needed anymore, so return it to the pool.
        if (scratch.is_valid()) {
          temps.IncludeScratch(scratch);
        }
        DoubleRegister double_value = temps.AcquireScratchDouble();
        __ Int32ToDouble(double_value, value);
        __ AllocateHeapNumber(node->register_snapshot(), object, double_value);
        __ Jump(*done);
      },
      object, value, input_output_alias ? res : Register::no_reg(), done, this);

  __ SmiTagInt32AndJumpIfFail(res, value, allocate_heap_number);

  if (input_output_alias) {
    __ Move(object, res);
  }
  __ bind(*done);
}

void Int32ToHeapNumber::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Int32ToHeapNumber::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  Register object = ToRegister(result());
  Register value = ToRegister(ValueInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_value = temps.AcquireScratchDouble();
  __ Int32ToDouble(double_value, value);
  __ AllocateHeapNumber(register_snapshot(), object, double_value);
}

void Uint32ToNumber::SetValueLocationConstraints() {
  UseRegister(ValueInput());
#ifdef V8_TARGET_ARCH_X64
  // We emit slightly more efficient code if result is the same as input.
  DefineSameAsFirst(this);
#else
  DefineAsRegister(this);
#endif
}
void Uint32ToNumber::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  ZoneLabelRef done(masm);
  Register value = ToRegister(ValueInput());
  Register object = ToRegister(result());
  // Unlike Int32ToNumber, object is allowed to alias value here (indeed, the
  // code is better if it does). The difference is that Uint32 smi tagging first
  // does a range check, and doesn't clobber `object` on failure.
  __ SmiTagUint32AndJumpIfFail(
      object, value,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, Register object, Register value,
             ZoneLabelRef done, Uint32ToNumber* node) {
            MaglevAssembler::TemporaryRegisterScope temps(masm);
            DoubleRegister double_value = temps.AcquireScratchDouble();
            __ Uint32ToDouble(double_value, value);
            __ AllocateHeapNumber(node->register_snapshot(), object,
                                  double_value);
            __ Jump(*done);
          },
          object, value, done, this));
  __ bind(*done);
}

void IntPtrToNumber::SetValueLocationConstraints() {
  UseRegister(ValueInput());
#ifdef V8_TARGET_ARCH_X64
  // We emit slightly more efficient code if result is the same as input.
  DefineSameAsFirst(this);
#else
  DefineAsRegister(this);
#endif
}

void IntPtrToNumber::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  ZoneLabelRef done(masm);
  Register value = ToRegister(ValueInput());
  Register object = ToRegister(result());
  // Unlike Int32ToNumber, object is allowed to alias value here (indeed, the
  // code is better if it does). The difference is that IntPtr smi tagging first
  // does a range check, and doesn't clobber `object` on failure.
  __ SmiTagIntPtrAndJumpIfFail(
      object, value,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, Register object, Register value,
             ZoneLabelRef done, IntPtrToNumber* node) {
            MaglevAssembler::TemporaryRegisterScope temps(masm);
            DoubleRegister double_value = temps.AcquireScratchDouble();
            __ IntPtrToDouble(double_value, value);
            __ AllocateHeapNumber(node->register_snapshot(), object,
                                  double_value);
            __ Jump(*done);
          },
          object, value, done, this));
  __ bind(*done);
}

namespace {

void GenerateHoleyFloat64ToHeapNumberOrUndefined(
    MaglevAssembler* masm, DoubleRegister value, Register result,
    const RegisterSnapshot& snapshot) {
  ZoneLabelRef done(masm);
  // Using return as scratch register.
  __ JumpIfHoleNan(
      value, result,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, Register result, ZoneLabelRef done) {
            // TODO(leszeks): Evaluate whether this is worth deferring.
            __ LoadRoot(result, RootIndex::kUndefinedValue);
            __ Jump(*done);
          },
          result, done));
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  Label not_undefined;
  __ JumpIfNotUndefinedNan(value, result, &not_undefined);
  __ LoadRoot(result, RootIndex::kUndefinedValue);
  __ Jump(*done, Label::kNear);
  __ bind(&not_undefined);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  __ AllocateHeapNumber(snapshot, result, value);
  __ bind(*done);
}

}  // namespace

void HoleyFloat64ToTagged::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void HoleyFloat64ToTagged::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register result_reg = ToRegister(result());
  Label box, done;
  __ TryTruncateDoubleToInt32(result_reg, value, &box);
  __ SmiTagInt32AndJumpIfFail(result_reg, &box);
  __ Jump(&done, Label::kNear);
  __ bind(&box);
  GenerateHoleyFloat64ToHeapNumberOrUndefined(masm, value, result_reg,
                                              register_snapshot());
  __ bind(&done);
}

void HoleyFloat64ToHeapNumberOrUndefined::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void HoleyFloat64ToHeapNumberOrUndefined::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  GenerateHoleyFloat64ToHeapNumberOrUndefined(
      masm, ToDoubleRegister(ValueInput()), ToRegister(result()),
      register_snapshot());
}

void Float64ToTagged::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Float64ToTagged::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register object = ToRegister(result());
  Label box, done;
  __ TryTruncateDoubleToInt32(object, value, &box);
  __ SmiTagInt32AndJumpIfFail(object, &box);
  __ Jump(&done, Label::kNear);
  __ bind(&box);
  __ AllocateHeapNumber(register_snapshot(), object, value);
  __ bind(&done);
}

void Float64ToHeapNumber::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Float64ToHeapNumber::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register object = ToRegister(result());
  __ AllocateHeapNumber(register_snapshot(), object, value);
}

void Float64RoundToFloat32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}

void Float64Round::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  if (kind_ == Kind::kNearest) {
    set_double_temporaries_needed(1);
  }
  DefineSameAsFirst(this);
}

void Int32AbsWithOverflow::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}

void Float64Abs::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}

void Int32CountLeadingZeros::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Int32CountLeadingZeros::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState&) {
  Register in = ToRegister(ValueInput());
  Register out = ToRegister(result());
  __ CountLeadingZerosInt32(out, in);
}

void TaggedCountLeadingZeros::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
  set_double_temporaries_needed(1);
}
void TaggedCountLeadingZeros::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState&) {
  Register in = ToRegister(ValueInput());
  Register out = ToRegister(result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_value = temps.AcquireDouble();
  Label is_not_smi, done;

  __ JumpIfNotSmi(in, &is_not_smi, Label::Distance::kNear);

  __ SmiToInt32(out, in);
  __ CountLeadingZerosInt32(out, out);
  __ Jump(&done, Label::Distance::kNear);

  __ bind(&is_not_smi);
  if (v8_flags.debug_code) {
    __ AssertObjectType(in, HEAP_NUMBER_TYPE, AbortReason::kUnexpectedValue);
  }
  // If heap number, get double value.
  __ LoadHeapNumberValue(double_value, in);
  __ TruncateDoubleToInt32(out, double_value);
  __ CountLeadingZerosInt32(out, out);

  __ bind(&done);
}

void Float64CountLeadingZeros::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Float64CountLeadingZeros::GenerateCode(MaglevAssembler* masm,
                                            const ProcessingState& state) {
  DoubleRegister in = ToDoubleRegister(ValueInput());
  Register out = ToRegister(result());
  __ TruncateDoubleToInt32(out, in);
  __ CountLeadingZerosInt32(out, out);
}

void CheckedSmiTagFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedSmiTagFloat64::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register object = ToRegister(result());

  __ TryTruncateDoubleToInt32(
      object, value, __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi));
  __ SmiTagInt32AndJumpIfFail(
      object, __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi));
}

void CheckedSmiTagHoleyFloat64::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedSmiTagHoleyFloat64::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register object = ToRegister(result());

  __ TryTruncateDoubleToInt32(
      object, value, __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi));
  __ SmiTagInt32AndJumpIfFail(
      object, __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi));
}

template <typename Derived, ValueRepresentation value_input_rep>
void StoreFloat64T<Derived, value_input_rep>::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  if constexpr (value_input_rep == ValueRepresentation::kFloat64) {
    if (static_cast<const Derived*>(this)->needs_nan_silencing()) {
      UseAndClobberRegister(ValueInput());
      return;
    }
  }
  UseRegister(ValueInput());
}
template <typename Derived, ValueRepresentation value_input_rep>
void StoreFloat64T<Derived, value_input_rep>::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  DoubleRegister value = ToDoubleRegister(ValueInput());

  __ AssertNotSmi(object);
  if constexpr (value_input_rep == ValueRepresentation::kFloat64) {
    if (static_cast<const Derived*>(this)->needs_nan_silencing()) {
      __ Float64SilenceNan(value);
    }
  }
  // For kHoleyFloat64 (UnsafeStoreHoleyFloat64), intentionally store raw bits
  // without converting hole NaNs to undefined NaNs, so holes stay holes.
  __ StoreFloat64(FieldMemOperand(object, offset()), value);
}

namespace {

// The 32 bits that {StoreInt32} writes for a constant value input, i.e. the
// low 32 bits of what loading the constant into a register would produce.
// Inlined allocations pass Smi constants unconverted for raw fields that hold
// a Smi-encoded length.
std::optional<int32_t> TryGetInt32ConstantForStoring(ValueNode* value) {
  switch (value->opcode()) {
    case Opcode::kInt32Constant:
      return value->Cast<Int32Constant>()->value();
    case Opcode::kUint32Constant:
      return static_cast<int32_t>(value->Cast<Uint32Constant>()->value());
    case Opcode::kSmiConstant:
      return static_cast<int32_t>(
          static_cast<intptr_t>(value->Cast<SmiConstant>()->value().ptr()));
    default:
      return {};
  }
}

}  // namespace

template <typename Derived, ValueRepresentation value_input_rep>
void StoreInt32T<Derived, value_input_rep>::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  if (TryGetInt32ConstantForStoring(ValueInput().node())) {
    // Stored as an immediate, so no register is needed for the value.
    UseAny(ValueInput());
  } else {
    UseRegister(ValueInput());
  }
}
template <typename Derived, ValueRepresentation value_input_rep>
void StoreInt32T<Derived, value_input_rep>::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());

  __ AssertNotSmi(object);
  if (ValueInput().operand().IsConstant()) {
    __ StoreInt32Field(object, offset(),
                       *TryGetInt32ConstantForStoring(ValueInput().node()));
    return;
  }
  Register value = ToRegister(ValueInput());
  __ StoreInt32(FieldMemOperand(object, offset()), value);
}

void StoreTaggedFieldNoWriteBarrier::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  if (MaglevAssembler::CanStoreTaggedConstant(ValueInput().node())) {
    // The constant is stored as an immediate and needs no register.
    UseAny(ValueInput());
  } else {
    UseRegister(ValueInput());
  }
}
void StoreTaggedFieldNoWriteBarrier::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());

  __ AssertNotSmi(object);

  if (ValueInput().operand().IsConstant()) {
    ValueNode* constant = ValueInput().node();
    DCHECK(MaglevAssembler::CanStoreTaggedConstant(constant));
    __ StoreTaggedFieldNoWriteBarrier(object, offset(), constant);
    __ AssertElidedWriteBarrier(object, constant, register_snapshot());
    return;
  }

  Register value = ToRegister(ValueInput());
  __ StoreTaggedFieldNoWriteBarrier(object, offset(), value);
  __ AssertElidedWriteBarrier(object, value, register_snapshot());
}

int StringAt::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kStringCharCodeAt)->nargs, 2);
  return std::max(2, AllocateDescriptor::GetStackParameterCount());
}
void StringAt::SetValueLocationConstraints() {
  UseAndClobberRegister(StringInput());
  UseAndClobberRegister(IndexInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
}
void StringAt::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  Register result_string = ToRegister(result());
  Register string = ToRegister(StringInput());
  Register index = ToRegister(IndexInput());
  Register char_code = string;

  ZoneLabelRef done(masm);
  Label cached_one_byte_string;

  RegisterSnapshot save_registers = register_snapshot();
  __ StringCharCodeOrCodePointAt(
      BuiltinStringPrototypeCharCodeOrCodePointAt::kCharCodeAt, save_registers,
      char_code, string, index, scratch, Register::no_reg(),
      &cached_one_byte_string);
  // StringCharCodeOrCodePointAt guarantees writing a valid unsigned 16-bit
  // code unit (uint16) into char_code, so extra masking is redundant.
  __ StringFromCharCode(save_registers, &cached_one_byte_string, result_string,
                        char_code, scratch,
                        MaglevAssembler::CharCodeMaskMode::kValueIsInRange);
}


int BuiltinStringPrototypeCharCodeOrCodePointAt::MaxCallStackArgs() const {
  DCHECK_EQ(Runtime::FunctionForId(Runtime::kStringCharCodeAt)->nargs, 2);
  return 2;
}
void BuiltinStringPrototypeCharCodeOrCodePointAt::
    SetValueLocationConstraints() {
  UseAndClobberRegister(StringInput());
  UseAndClobberRegister(IndexInput());
  DefineAsRegister(this);
  // TODO(victorgomes): Add a mode to the register allocator where we ensure
  // input cannot alias with output. We can then remove the second scratch.
  set_temporaries_needed(
      mode() == BuiltinStringPrototypeCharCodeOrCodePointAt::kCodePointAt ? 2
                                                                          : 1);
}
void BuiltinStringPrototypeCharCodeOrCodePointAt::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch1 = temps.Acquire();
  Register scratch2 = Register::no_reg();
  if (mode() == BuiltinStringPrototypeCharCodeOrCodePointAt::kCodePointAt) {
    scratch2 = temps.Acquire();
  }
  Register string = ToRegister(StringInput());
  Register index = ToRegister(IndexInput());
  ZoneLabelRef done(masm);
  RegisterSnapshot save_registers = register_snapshot();
  __ StringCharCodeOrCodePointAt(mode(), save_registers, ToRegister(result()),
                                 string, index, scratch1, scratch2, *done);
  __ bind(*done);
}


void StringLength::SetValueLocationConstraints() {
  UseRegister(StringInput());
  DefineAsRegister(this);
}
void StringLength::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  __ StringLength(ToRegister(result()), ToRegister(StringInput()));
}

namespace {

// A constant slice index that is negative or at least String::kMaxLength is
// clamped from the string length alone, so it never needs to be in a register.
bool IsClampedFromLength(std::optional<int32_t> index) {
  return index.has_value() &&
         (*index < 0 || *index >= static_cast<int32_t>(String::kMaxLength));
}

bool IsLength(std::optional<int32_t> index) {
  return index.has_value() &&
         *index >= static_cast<int32_t>(String::kMaxLength);
}

}  // namespace

void StringSlice::SetValueLocationConstraints() {
  using D = StringSubstringDescriptor;
  UseFixed(StringInput(), D::GetRegisterParameter(D::kString));
  auto use_index = [&](Input input, int input_index, Register reg) {
    if (IsClampedFromLength(TryGetInt32ConstantInput(input_index))) {
      UseAny(input);
      RequireSpecificTemporary(reg);
    } else {
      UseAndClobberFixed(input, reg);
    }
  };
  use_index(StartIndexInput(), kStartIndexIndex,
            D::GetRegisterParameter(D::kFrom));
  use_index(EndIndexInput(), kEndIndexIndex, D::GetRegisterParameter(D::kTo));
  DefineAsFixed(this, kReturnRegister0);
  // An end that is the length gets the length directly.
  if (!IsLength(TryGetInt32ConstantInput(kEndIndexIndex))) {
    set_temporaries_needed(1);
  }
}

void StringSlice::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  using D = StringSubstringDescriptor;
  Register string = ToRegister(StringInput());
  Register start = D::GetRegisterParameter(D::kFrom);
  Register end = D::GetRegisterParameter(D::kTo);
  std::optional<int32_t> end_constant =
      TryGetInt32ConstantInput(kEndIndexIndex);

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  // The index registers can be temporaries too; keep them for the indices.
  temps.SetAvailable(temps.Available() - RegList{start, end});
  Register length = IsLength(end_constant) ? end : temps.Acquire();

  __ StringLength(length, string);

  // Clamp a relative index to [0, length]. A constant index has a known
  // sign, so at most one of the two checks remains.
  auto clamp = [&](Register index, int input_index) {
    std::optional<int32_t> constant = TryGetInt32ConstantInput(input_index);
    Label done;
    if (constant) {
      if (IsLength(constant)) {
        if (index != length) __ Move(index, length);
      } else if (*constant > 0) {
        DCHECK_EQ(ToRegister(input(input_index)), index);
        __ CompareInt32AndJumpIf(index, length, kLessThan, &done);
        __ Move(index, length);
      } else if (*constant < 0) {
        __ AddInt32(index, length, *constant);
        __ CompareInt32AndJumpIf(index, 0, kGreaterThanEqual, &done);
        __ Move(index, 0);
      } else {
        DCHECK_EQ(ToRegister(input(input_index)), index);
      }
      __ bind(&done);
      return;
    }

    Label is_neg;
    __ CompareInt32AndJumpIf(index, 0, kLessThan, &is_neg);

    // index >= 0
    __ CompareInt32AndJumpIf(index, length, kLessThan, &done);
    __ Move(index, length);
    __ Jump(&done);

    __ bind(&is_neg);
    // index < 0
    __ AddInt32(index, length);
    __ CompareInt32AndJumpIf(index, 0, kGreaterThanEqual, &done);
    __ Move(index, 0);

    __ bind(&done);
  };
  clamp(start, kStartIndexIndex);
  clamp(end, kEndIndexIndex);

  Label empty_string;
  __ CompareInt32AndJumpIf(end, start, kLessThanEqual, &empty_string);

  __ CallBuiltin<Builtin::kStringSubstring>(string, start, end);

  Label done_all;
  __ Jump(&done_all);

  __ bind(&empty_string);
  __ LoadRoot(kReturnRegister0, RootIndex::kempty_string);

  __ bind(&done_all);
}

void StringIndexOf::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStringIndexOf>::type;
  UseFixed(StringInput(), D::GetRegisterParameter(0));
  UseFixed(SearchStringInput(), D::GetRegisterParameter(1));
  UseFixed(PositionInput(), D::GetRegisterParameter(2));
  DefineAsFixed(this, kReturnRegister0);
}
void StringIndexOf::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStringIndexOf>(StringInput(), SearchStringInput(),
                                          PositionInput());
}

#ifdef V8_INTL_SUPPORT
void StringLocaleCompareIntl::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStringFastLocaleCompare>::type;
  UseFixed(LocaleCompareFnInput(), D::GetRegisterParameter(0));
  UseFixed(LeftInput(), D::GetRegisterParameter(1));
  UseFixed(RightInput(), D::GetRegisterParameter(2));
  UseFixed(LocalesInput(), D::GetRegisterParameter(3));
  DefineAsFixed(this, kReturnRegister0);
}
void StringLocaleCompareIntl::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStringFastLocaleCompare>(
      masm->native_context().object(),  // context
      LocaleCompareFnInput(), LeftInput(), RightInput(), LocalesInput());
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void StringToLowerCaseIntl::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kStringToLowerCaseIntl>::type;
  UseFixed(StringInput(), D::GetRegisterParameter(D::kString));
  DefineAsFixed(this, kReturnRegister0);
}
void StringToLowerCaseIntl::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStringToLowerCaseIntl>(
      masm->native_context().object(),  // context
      StringInput());
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void StringToUpperCaseIntl::SetValueLocationConstraints() {
  UseAny(StringInput());
  DefineAsFixed(this, kReturnRegister0);
}
void StringToUpperCaseIntl::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ Push(StringInput());
  __ Move(kContextRegister, masm->native_context().object());
  __ CallRuntime(Runtime::kStringToUpperCaseIntl, 1);
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}
#endif  // V8_INTL_SUPPORT

void StringSubstring::SetValueLocationConstraints() {
  using D = StringSubstringDescriptor;
  UseFixed(StringInput(), D::GetRegisterParameter(D::kString));
  UseAndClobberFixed(FromInput(), D::GetRegisterParameter(D::kFrom));
  UseAndClobberFixed(ToInput(), D::GetRegisterParameter(D::kTo));
  DefineAsFixed(this, kReturnRegister0);
  set_temporaries_needed(0);
}
void StringSubstring::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  Register string = ToRegister(StringInput());
  Register from = ToRegister(FromInput());
  Register to = ToRegister(ToInput());

  __ CallBuiltin<Builtin::kStringSubstring>(string, from, to);
}

void StringConcat::SetValueLocationConstraints() {
  using D = StringAdd_NoMapCheckDescriptor;
  UseFixed(LeftInput(), D::GetRegisterParameter(D::kLeft));
  UseFixed(RightInput(), D::GetRegisterParameter(D::kRight));
  DefineAsFixed(this, kReturnRegister0);
}
void StringConcat::GenerateCode(MaglevAssembler* masm,
                                const ProcessingState& state) {
  __ CallBuiltin<Builtin::kStringAdd_NoMapCheck>(
      masm->native_context().object(),  // context
      LeftInput(),                      // left
      RightInput()                      // right
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
  DCHECK_EQ(kReturnRegister0, ToRegister(result()));
}

void ConsStringMap::SetValueLocationConstraints() {
  UseRegister(LeftInput());
  UseRegister(RightInput());
  DefineSameAsFirst(this);
}
void ConsStringMap::GenerateCode(MaglevAssembler* masm,
                                 const ProcessingState& state) {
  Label two_byte, ok;
  Register res = ToRegister(result());
  Register left = ToRegister(LeftInput());
  Register right = ToRegister(RightInput());

  // Fast case for when the lhs() (which is identical to the result) happens to
  // contain the result for one byte string map inputs. In this case we only
  // need to check the rhs() and if it is one byte too, already have the result
  // in the correct register.
  bool left_contains_one_byte_res_map =
      LeftInput().node()->Is<RootConstant>() &&
      LeftInput().node()->Cast<RootConstant>()->index() ==
          RootIndex::kConsOneByteStringMap;

#ifdef V8_STATIC_ROOTS
  static_assert(InstanceTypeChecker::kOneByteStringMapBit == 0 ||
                InstanceTypeChecker::kTwoByteStringMapBit == 0);
  auto TestForTwoByte = [&](Register reg, Register second) {
    if constexpr (InstanceTypeChecker::kOneByteStringMapBit == 0) {
      // Two-byte is represented as 1: Check if either of them have the two-byte
      // bit set
      if (second != no_reg) {
        __ OrInt32(reg, second);
      }
      __ TestInt32AndJumpIfAnySet(reg,
                                  InstanceTypeChecker::kStringMapEncodingMask,
                                  &two_byte, Label::kNear);
    } else {
      // One-byte is represented as 1: Check that both of them have the one-byte
      // bit set
      if (second != no_reg) {
        __ AndInt32(reg, second);
      }
      __ TestInt32AndJumpIfAllClear(reg,
                                    InstanceTypeChecker::kStringMapEncodingMask,
                                    &two_byte, Label::kNear);
    }
  };
  if (left_contains_one_byte_res_map) {
    TestForTwoByte(right, no_reg);
  } else {
    TestForTwoByte(left, right);
  }
#else
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.AcquireScratch();
  static_assert(kTwoByteStringTag == 0);
  constexpr int kInstanceTypeEncodingByteOffset =
      offsetof(Map, instance_type_) + (V8_TARGET_BIG_ENDIAN_BOOL ? 1 : 0);
  if (left_contains_one_byte_res_map) {
    __ LoadByte(scratch,
                FieldMemOperand(right, kInstanceTypeEncodingByteOffset));
    __ TestInt32AndJumpIfAllClear(scratch, kStringEncodingMask, &two_byte,
                                  Label::kNear);
  } else {
    __ LoadByte(left, FieldMemOperand(left, kInstanceTypeEncodingByteOffset));
    if (left != right) {
      __ LoadByte(scratch,
                  FieldMemOperand(right, kInstanceTypeEncodingByteOffset));
      __ AndInt32(scratch, left);
      __ TestInt32AndJumpIfAllClear(scratch, kStringEncodingMask, &two_byte,
                                    Label::kNear);
    } else {
      __ TestInt32AndJumpIfAllClear(left, kStringEncodingMask, &two_byte,
                                    Label::kNear);
    }
  }
#endif  // V8_STATIC_ROOTS
  DCHECK_EQ(left, res);
  if (!left_contains_one_byte_res_map) {
    __ LoadRoot(res, RootIndex::kConsOneByteStringMap);
  }
  __ Jump(&ok, Label::kNear);

  __ bind(&two_byte);
  __ LoadRoot(res, RootIndex::kConsTwoByteStringMap);
  __ bind(&ok);
}

void UnwrapStringWrapper::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void UnwrapStringWrapper::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register input = ToRegister(ValueInput());
  Label done;
  __ JumpIfString(input, &done, Label::kNear);
  __ LoadTaggedField(input, input, offsetof(JSPrimitiveWrapper, value_));
  __ bind(&done);
}

void StringEqual::SetValueLocationConstraints() {
  using D = StringEqualDescriptor;
  UseFixed(LeftInput(), D::GetRegisterParameter(D::kLeft));
  UseFixed(RightInput(), D::GetRegisterParameter(D::kRight));
  set_temporaries_needed(1);
  RequireSpecificTemporary(D::GetRegisterParameter(D::kLength));
  DefineAsFixed(this, kReturnRegister0);
}
void StringEqual::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  using D = StringEqualDescriptor;
  Label done, if_equal, if_not_equal;
  Register left = ToRegister(LeftInput());
  Register right = ToRegister(RightInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register left_length = temps.Acquire();
  Register right_length = D::GetRegisterParameter(D::kLength);

  __ CmpTagged(left, right);
  __ JumpIf(kEqual, &if_equal,
            // Debug checks in StringLength can make this jump too long for a
            // near jump.
            v8_flags.debug_code ? Label::kFar : Label::kNear);

  if (input_mode() == StringEqualInputMode::kStringsOrOddballs) {
    // This code is only used for strict equality. If either left or right is
    // not a string, then they must be non-equal (they cannot be the same
    // oddball, since that was checked above).
    __ JumpIfNotString(left, &if_not_equal);
    __ JumpIfNotString(right, &if_not_equal);
  }
  __ StringLength(left_length, left);
  __ StringLength(right_length, right);
  __ CompareInt32AndJumpIf(left_length, right_length, kNotEqual, &if_not_equal,
                           Label::Distance::kNear);

  // The inputs are already in the right registers. The |left| and |right|
  // inputs were required to come in in the left/right inputs of the builtin,
  // and the |length| input of the builtin is where we loaded the length of the
  // right string (which matches the length of the left string when we get
  // here).
  DCHECK_EQ(right_length, D::GetRegisterParameter(D::kLength));
  __ CallBuiltin<Builtin::kStringEqual>(LeftInput(), RightInput(),
                                        D::GetRegisterParameter(D::kLength));
  masm->DefineLazyDeoptPoint(this->lazy_deopt_info());
  __ Jump(&done, Label::Distance::kNear);

  __ bind(&if_equal);
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ Jump(&done, Label::Distance::kNear);

  __ bind(&if_not_equal);
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);

  __ bind(&done);
}

namespace {

// A tagged equality compare with a Smi constant input reads it as an
// immediate instead of materializing it in a register. Only equality: it
// commutes, so the constant can be either input.
void UseRegisterOrSmiImmediateForEquality(Input left, Input right) {
  if (right.node()->Is<SmiConstant>()) {
    UseRegister(left);
    UseAny(right);
  } else if (left.node()->Is<SmiConstant>()) {
    UseAny(left);
    UseRegister(right);
  } else {
    UseRegister(left);
    UseRegister(right);
  }
}

struct SmiImmediateCompare {
  Register reg;
  Tagged<Smi> value;
};

// The register operand and immediate of a tagged equality compare whose other
// input is a Smi constant, or nullopt when neither input is one.
std::optional<SmiImmediateCompare> TryGetSmiImmediateForEquality(Input left,
                                                                 Input right) {
  if (auto* constant = right.node()->TryCast<SmiConstant>()) {
    return SmiImmediateCompare{ToRegister(left), constant->value()};
  }
  if (auto* constant = left.node()->TryCast<SmiConstant>()) {
    return SmiImmediateCompare{ToRegister(right), constant->value()};
  }
  return std::nullopt;
}

}  // namespace

void TaggedEqual::SetValueLocationConstraints() {
  UseRegisterOrSmiImmediateForEquality(LeftInput(), RightInput());
  DefineAsRegister(this);
}
void TaggedEqual::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  Label done, if_equal;
  if (auto imm = TryGetSmiImmediateForEquality(LeftInput(), RightInput())) {
    __ CompareTaggedAndJumpIf(imm->reg, imm->value, kEqual, &if_equal,
                              Label::Distance::kNear);
  } else {
    __ CmpTagged(ToRegister(LeftInput()), ToRegister(RightInput()));
    __ JumpIf(kEqual, &if_equal, Label::Distance::kNear);
  }
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);
  __ Jump(&done);
  __ bind(&if_equal);
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ bind(&done);
}

void TaggedNotEqual::SetValueLocationConstraints() {
  UseRegisterOrSmiImmediateForEquality(LeftInput(), RightInput());
  DefineAsRegister(this);
}
void TaggedNotEqual::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  Label done, if_equal;
  if (auto imm = TryGetSmiImmediateForEquality(LeftInput(), RightInput())) {
    __ CompareTaggedAndJumpIf(imm->reg, imm->value, kEqual, &if_equal,
                              Label::Distance::kNear);
  } else {
    __ CmpTagged(ToRegister(LeftInput()), ToRegister(RightInput()));
    __ JumpIf(kEqual, &if_equal, Label::Distance::kNear);
  }
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ Jump(&done);
  __ bind(&if_equal);
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);
  __ bind(&done);
}

int TestInstanceOf::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kInstanceOf_WithFeedback>::type;
  return D::GetStackParameterCount();
}
void TestInstanceOf::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kInstanceOf_WithFeedback>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ObjectInput(), D::GetRegisterParameter(D::kLeft));
  UseFixed(CallableInput(), D::GetRegisterParameter(D::kRight));
  DefineAsFixed(this, kReturnRegister0);
}
void TestInstanceOf::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  __ CallBuiltin<Builtin::kInstanceOf_WithFeedback>(
      ContextInput(),      // context
      ObjectInput(),       // left
      CallableInput(),     // right
      feedback().index(),  // feedback slot
      feedback().vector    // feedback vector
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void TestTypeOf::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
#ifdef V8_TARGET_ARCH_ARM
  set_temporaries_needed(1);
#endif
}
void TestTypeOf::GenerateCode(MaglevAssembler* masm,
                              const ProcessingState& state) {
#ifdef V8_TARGET_ARCH_ARM
  // Arm32 needs one extra scratch register for TestTypeOf, so take a maglev
  // temporary and allow it to be used as a macro assembler scratch register.
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  temps.IncludeScratch(temps.Acquire());
#endif
  Register object = ToRegister(ValueInput());
  Label is_true, is_false, done;
  __ TestTypeOf(object, literal_, &is_true, Label::Distance::kNear, true,
                &is_false, Label::Distance::kNear, false);
  // Fallthrough into true.
  __ bind(&is_true);
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ Jump(&done, Label::Distance::kNear);
  __ bind(&is_false);
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);
  __ bind(&done);
}

void ToBoolean::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ToBoolean::GenerateCode(MaglevAssembler* masm,
                             const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  Register return_value = ToRegister(result());
  Label done;
  ZoneLabelRef object_is_true(masm), object_is_false(masm);
  // TODO(leszeks): We're likely to be calling this on an existing boolean --
  // maybe that's a case we should fast-path here and reuse that boolean value?
  __ ToBoolean(object, check_type(), object_is_true, object_is_false, true);
  __ bind(*object_is_true);
  __ LoadRoot(return_value, RootIndex::kTrueValue);
  __ Jump(&done);
  __ bind(*object_is_false);
  __ LoadRoot(return_value, RootIndex::kFalseValue);
  __ bind(&done);
}

void ToBooleanLogicalNot::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void ToBooleanLogicalNot::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  Register return_value = ToRegister(result());
  Label done;
  ZoneLabelRef object_is_true(masm), object_is_false(masm);
  __ ToBoolean(object, check_type(), object_is_true, object_is_false, true);
  __ bind(*object_is_true);
  __ LoadRoot(return_value, RootIndex::kFalseValue);
  __ Jump(&done);
  __ bind(*object_is_false);
  __ LoadRoot(return_value, RootIndex::kTrueValue);
  __ bind(&done);
}

int ToName::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kToName>::type;
  return D::GetStackParameterCount();
}
void ToName::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kToName>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kInput));
  DefineAsFixed(this, kReturnRegister0);
}
void ToName::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  __ CallBuiltin<Builtin::kToName>(ContextInput(),  // context
                                   ValueInput()     // input
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int ToNumberOrNumeric::MaxCallStackArgs() const {
  return TypeConversionDescriptor::GetStackParameterCount();
}
void ToNumberOrNumeric::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_temporaries_needed(1);
  DefineAsRegister(this);
}
void ToNumberOrNumeric::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  ZoneLabelRef done(masm);
  Label move_and_return;
  Register object = ToRegister(ValueInput());
  Register result_reg = ToRegister(result());

  __ JumpIfSmi(object, &move_and_return, Label::kNear);
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  __ CompareMapWithRoot(object, RootIndex::kHeapNumberMap, scratch);
  __ JumpToDeferredIf(
      kNotEqual,
      [](MaglevAssembler* masm, Object::Conversion mode, Register object,
         Register result_reg, ToNumberOrNumeric* node, ZoneLabelRef done) {
        {
          RegisterSnapshot snapshot = node->register_snapshot();
          snapshot.live_registers.clear(result_reg);
          SaveRegisterStateForCall save_register_state(masm, snapshot);
          switch (mode) {
            case Object::Conversion::kToNumber:
              __ CallBuiltin<Builtin::kToNumber>(
                  masm->native_context().object(), object);
              break;
            case Object::Conversion::kToNumeric:
              __ CallBuiltin<Builtin::kToNumeric>(
                  masm->native_context().object(), object);
              break;
          }
          masm->DefineExceptionHandlerPoint(node);
          save_register_state.DefineSafepointWithLazyDeopt(
              node->lazy_deopt_info());
          __ Move(result_reg, kReturnRegister0);
        }
        __ Jump(*done);
      },
      mode(), object, result_reg, this, done);
  __ bind(&move_and_return);
  __ Move(result_reg, object);

  __ bind(*done);
}

int ToObject::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kToObject>::type;
  return D::GetStackParameterCount();
}
void ToObject::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kToObject>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kInput));
  DefineAsFixed(this, kReturnRegister0);
}
void ToObject::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  Label call_builtin, done;
  // Avoid the builtin call if {value} is a JSReceiver.
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(value);
  } else {
    __ JumpIfSmi(value, &call_builtin, Label::Distance::kNear);
  }
  __ JumpIfJSAnyIsNotPrimitive(value, &done, Label::Distance::kNear);
  __ bind(&call_builtin);
  __ CallBuiltin<Builtin::kToObject>(ContextInput(),  // context
                                     ValueInput()     // input
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
  __ bind(&done);
}

int ToString::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kToString>::type;
  return D::GetStackParameterCount();
}
void ToString::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kToString>::type;
  UseFixed(ContextInput(), kContextRegister);
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kO));
  DefineAsFixed(this, kReturnRegister0);
}
void ToString::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  Label call_builtin, done;
  // Avoid the builtin call if {value} is a string.
  __ JumpIfSmi(value, &call_builtin, Label::Distance::kNear);
  __ JumpIfString(value, &done, Label::Distance::kNear);
  __ bind(&call_builtin);
  if (mode() == kConvertSymbol) {
    __ CallBuiltin<Builtin::kToStringConvertSymbol>(ContextInput(),  // context
                                                    ValueInput());   // input
  } else {
    __ CallBuiltin<Builtin::kToString>(ContextInput(),  // context
                                       ValueInput());   // input
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
  __ bind(&done);
}

#define DEFINE_NUMBER_TO_STRING(Name)                                       \
  void Name##ToString::SetValueLocationConstraints() {                      \
    using D = CallInterfaceDescriptorFor<Builtin::k##Name##ToString>::type; \
    UseFixed(ValueInput(), D::GetRegisterParameter(D::kInput));             \
    DefineAsFixed(this, kReturnRegister0);                                  \
  }                                                                         \
  void Name##ToString::GenerateCode(MaglevAssembler* masm,                  \
                                    const ProcessingState& state) {         \
    __ CallBuiltin<Builtin::k##Name##ToString>(ValueInput());               \
    masm->DefineLazyDeoptPoint(this->lazy_deopt_info());                    \
  }
DEFINE_NUMBER_TO_STRING(Int32)
DEFINE_NUMBER_TO_STRING(Smi)
DEFINE_NUMBER_TO_STRING(Number)
#undef DEFINE_NUMBER_TO_STRING

void Float64ToString::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kFloat64ToString>::type;
  UseFixed(ValueInput(), D::GetDoubleRegisterParameter(D::kInput));
  DefineAsFixed(this, kReturnRegister0);
}
void Float64ToString::GenerateCode(MaglevAssembler* masm,
                                   const ProcessingState& state) {
  __ CallBuiltin(Builtin::kFloat64ToString);
  masm->DefineLazyDeoptPoint(this->lazy_deopt_info());
}

namespace {
enum class TdzCheckMode { kThrowIfTdzHole, kThrowIfNotTdzHole };

template <TdzCheckMode kMode, typename NodeT, typename Function>
void EmitThrowForTdzHole(MaglevAssembler* masm, NodeT* node,
                         Function&& emit_throw) {
  constexpr bool kThrowIfTdzHole = kMode == TdzCheckMode::kThrowIfTdzHole;
  if (std::optional<bool> is_tdz_hole = __ TryEvaluateIsRootConstant(
          node->ValueInput(), RootIndex::kTdzHoleValue)) {
#ifdef V8_ENABLE_TDZ_HOLE
    if (v8_flags.debug_code) {
      std::optional<bool> is_the_hole = __ TryEvaluateIsRootConstant(
          node->ValueInput(), RootIndex::kTheHoleValue);
      if (is_the_hole.value()) {
        __ Abort(AbortReason::kUnexpectedValue);
      }
    }
#endif
    if (is_tdz_hole.value() == kThrowIfTdzHole) {
      if (v8_flags.code_comments) __ RecordComment("-- Jump to deferred code");
      __ Jump(__ MakeDeferredCode(std::forward<Function>(emit_throw), node));
    } else {
      new (node->exception_handler_info()) ExceptionHandlerInfo();
      masm->DefineExceptionHandlerPoint(node);
    }
    return;
  }
#ifdef V8_ENABLE_TDZ_HOLE
  if (v8_flags.debug_code) {
    __ Assert(NegateCondition(__ IsRootConstant(node->ValueInput(),
                                                RootIndex::kTheHoleValue)),
              AbortReason::kUnexpectedValue);
  }
#endif
  Condition cond =
      __ IsRootConstant(node->ValueInput(), RootIndex::kTdzHoleValue);
  if constexpr (!kThrowIfTdzHole) {
    cond = NegateCondition(cond);
  }
  __ JumpToDeferredIf(cond, std::forward<Function>(emit_throw), node);
}
}  // namespace

int ThrowReferenceErrorIfTdzHole::MaxCallStackArgs() const { return 1; }
void ThrowReferenceErrorIfTdzHole::SetValueLocationConstraints() {
  UseAny(ValueInput());
}
void ThrowReferenceErrorIfTdzHole::GenerateCode(MaglevAssembler* masm,
                                                const ProcessingState& state) {
  EmitThrowForTdzHole<TdzCheckMode::kThrowIfTdzHole>(
      masm, this,
      [](MaglevAssembler* masm, ThrowReferenceErrorIfTdzHole* node) {
        __ Push(node->name().object());
        __ Move(kContextRegister, masm->native_context().object());
        __ CallRuntime(Runtime::kThrowAccessedUninitializedVariable, 1);
        masm->DefineExceptionHandlerAndLazyDeoptPoint(node);
        __ Abort(AbortReason::kUnexpectedReturnFromThrow);
      });
}

int ThrowSuperNotCalledIfTdzHole::MaxCallStackArgs() const { return 0; }
void ThrowSuperNotCalledIfTdzHole::SetValueLocationConstraints() {
  UseAny(ValueInput());
}
void ThrowSuperNotCalledIfTdzHole::GenerateCode(MaglevAssembler* masm,
                                                const ProcessingState& state) {
  EmitThrowForTdzHole<TdzCheckMode::kThrowIfTdzHole>(
      masm, this,
      [](MaglevAssembler* masm, ThrowSuperNotCalledIfTdzHole* node) {
        __ Move(kContextRegister, masm->native_context().object());
        __ CallRuntime(Runtime::kThrowSuperNotCalled, 0);
        masm->DefineExceptionHandlerAndLazyDeoptPoint(node);
        __ Abort(AbortReason::kUnexpectedReturnFromThrow);
      });
}

int ThrowSuperAlreadyCalledIfNotTdzHole::MaxCallStackArgs() const { return 0; }
void ThrowSuperAlreadyCalledIfNotTdzHole::SetValueLocationConstraints() {
  UseAny(ValueInput());
}
void ThrowSuperAlreadyCalledIfNotTdzHole::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  EmitThrowForTdzHole<TdzCheckMode::kThrowIfNotTdzHole>(
      masm, this,
      [](MaglevAssembler* masm, ThrowSuperAlreadyCalledIfNotTdzHole* node) {
        __ Move(kContextRegister, masm->native_context().object());
        __ CallRuntime(Runtime::kThrowSuperAlreadyCalledError, 0);
        masm->DefineExceptionHandlerAndLazyDeoptPoint(node);
        __ Abort(AbortReason::kUnexpectedReturnFromThrow);
      });
}

int ThrowIfNotCallable::MaxCallStackArgs() const { return 1; }
void ThrowIfNotCallable::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_temporaries_needed(1);
}
void ThrowIfNotCallable::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  Label* if_not_callable = __ MakeDeferredCode(
      [](MaglevAssembler* masm, ThrowIfNotCallable* node) {
        __ Push(node->ValueInput());
        __ Move(kContextRegister, masm->native_context().object());
        __ CallRuntime(Runtime::kThrowCalledNonCallable, 1);
        masm->DefineExceptionHandlerAndLazyDeoptPoint(node);
        __ Abort(AbortReason::kUnexpectedReturnFromThrow);
      },
      this);

  Register value_reg = ToRegister(ValueInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  __ JumpIfNotCallable(value_reg, scratch, CheckType::kCheckHeapObject,
                       if_not_callable);
}

int ThrowIfNotSuperConstructor::MaxCallStackArgs() const { return 2; }
void ThrowIfNotSuperConstructor::SetValueLocationConstraints() {
  UseRegister(ConstructorInput());
  UseRegister(FunctionInput());
  set_temporaries_needed(1);
}
void ThrowIfNotSuperConstructor::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  __ LoadMap(scratch, ToRegister(ConstructorInput()));
  static_assert(Map::kBitFieldOffsetEnd + 1 - offsetof(Map, bit_field_) == 1);
  __ TestUint8AndJumpIfAllClear(
      FieldMemOperand(scratch, offsetof(Map, bit_field_)),
      Map::Bits1::IsConstructorBit::kMask,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, ThrowIfNotSuperConstructor* node) {
            __ Push(ToRegister(node->ConstructorInput()),
                    ToRegister(node->FunctionInput()));
            __ Move(kContextRegister, masm->native_context().object());
            __ CallRuntime(Runtime::kThrowNotSuperConstructor, 2);
            masm->DefineExceptionHandlerAndLazyDeoptPoint(node);
            __ Abort(AbortReason::kUnexpectedReturnFromThrow);
          },
          this));
}

void BitcastUint32ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void BitcastUint32ToInt32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  DCHECK_EQ(value, ToRegister(result()));
  if constexpr (IsZeroExtendedRepresentation(ValueRepresentation::kUint32) !=
                IsZeroExtendedRepresentation(ValueRepresentation::kInt32)) {
    // The uint32 input and the int32 result carry different extensions, so
    // explicitly re-establish the sign extension of the result.
    __ SignExtend32To64Bits(value, value);
  }
}

void BitcastInt32ToUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void BitcastInt32ToUint32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  DCHECK_EQ(value, ToRegister(result()));
  if constexpr (IsZeroExtendedRepresentation(ValueRepresentation::kUint32) !=
                IsZeroExtendedRepresentation(ValueRepresentation::kInt32)) {
    // The int32 input and the uint32 result carry different extensions, so
    // explicitly re-establish the zero extension of the result.
    __ ZeroExtend32To64Bits(value, value);
  }
}

void TruncateFloat64ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void TruncateFloat64ToInt32::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  __ TruncateDoubleToInt32(ToRegister(result()),
                           ToDoubleRegister(ValueInput()));
}

void TruncateHoleyFloat64ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void TruncateHoleyFloat64ToInt32::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  __ TruncateDoubleToInt32(ToRegister(result()),
                           ToDoubleRegister(ValueInput()));
}

void CheckedFloat64ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedFloat64ToInt32::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ TryTruncateDoubleToInt32(
      ToRegister(result()), ToDoubleRegister(ValueInput()),
      __ GetDeoptLabel(this, DeoptimizeReason::kNotInt32));
}

void CheckedFloat64ToIndex::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedFloat64ToIndex::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  Label done;
  __ TryChangeFloat64ToIndex(
      ToRegister(result()), ToDoubleRegister(ValueInput()), &done,
      __ GetDeoptLabel(this, DeoptimizeReason::kNotInt32));
  __ bind(&done);
}

void CheckedHoleyFloat64ToIndex::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedHoleyFloat64ToIndex::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  Label done;
  __ TryChangeFloat64ToIndex(
      ToRegister(result()), ToDoubleRegister(ValueInput()), &done,
      __ GetDeoptLabel(this, DeoptimizeReason::kNotInt32));
  __ bind(&done);
}

void CheckedFloat64ToUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedFloat64ToUint32::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  __ TryTruncateDoubleToUint32(
      ToRegister(result()), ToDoubleRegister(ValueInput()),
      __ GetDeoptLabel(this, DeoptimizeReason::kNotUint32));
}

void CheckedHoleyFloat64ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedHoleyFloat64ToInt32::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  __ TryTruncateDoubleToInt32(
      ToRegister(result()), ToDoubleRegister(ValueInput()),
      __ GetDeoptLabel(this, DeoptimizeReason::kNotInt32));
}

void CheckedHoleyFloat64ToUint32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedHoleyFloat64ToUint32::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  __ TryTruncateDoubleToUint32(
      ToRegister(result()), ToDoubleRegister(ValueInput()),
      __ GetDeoptLabel(this, DeoptimizeReason::kNotUint32));
}

void CheckedFloat64ToSmiSizedInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedFloat64ToSmiSizedInt32::GenerateCode(MaglevAssembler* masm,
                                                 const ProcessingState& state) {
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  Register res = ToRegister(result());
  __ TryTruncateDoubleToInt32(res, ToDoubleRegister(ValueInput()), fail);
  __ CheckInt32IsSmi(res, fail);
}

void CheckedHoleyFloat64ToSmiSizedInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void CheckedHoleyFloat64ToSmiSizedInt32::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotASmi);
  Register res = ToRegister(result());
  __ TryTruncateDoubleToInt32(res, ToDoubleRegister(ValueInput()), fail);
  __ CheckInt32IsSmi(res, fail);
}

void UnsafeFloat64ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void UnsafeFloat64ToInt32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
#ifdef DEBUG
  Label fail, start;
  __ Jump(&start);
  __ bind(&fail);
  __ Abort(AbortReason::kFloat64IsNotAInt32);

  __ bind(&start);
  __ TryTruncateDoubleToInt32(ToRegister(result()),
                              ToDoubleRegister(ValueInput()), &fail);
#else
  // TODO(dmercadier): TruncateDoubleToInt32 does additional work when the
  // double doesn't fit in a 32-bit integer. This is not necessary for
  // UnsafeFloat64ToInt32 (since we statically know that it the double
  // fits in a 32-bit int) and could be instead just a Cvttsd2si (x64) or Fcvtzs
  // (arm64).
  __ TruncateDoubleToInt32(ToRegister(result()),
                           ToDoubleRegister(ValueInput()));
#endif
}

void UnsafeHoleyFloat64ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void UnsafeHoleyFloat64ToInt32::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
#ifdef DEBUG
  Label fail, start;
  __ Jump(&start);
  __ bind(&fail);
  __ Abort(AbortReason::kFloat64IsNotAInt32);

  __ bind(&start);
  __ TryTruncateDoubleToInt32(ToRegister(result()),
                              ToDoubleRegister(ValueInput()), &fail);
#else
  // TODO(dmercadier): TruncateDoubleToInt32 does additional work when the
  // double doesn't fit in a 32-bit integer. This is not necessary for
  // UnsafeHoleyFloat64ToInt32 (since we statically know that it the double
  // fits in a 32-bit int) and could be instead just a Cvttsd2si (x64) or Fcvtzs
  // (arm64).
  __ TruncateDoubleToInt32(ToRegister(result()),
                           ToDoubleRegister(ValueInput()));
#endif
}

void CheckedUint32ToInt32::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedUint32ToInt32::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register input_reg = ToRegister(ValueInput());
  Label* fail = __ GetDeoptLabel(this, DeoptimizeReason::kNotInt32);
  __ CompareInt32AndJumpIf(input_reg, 0, kLessThan, fail);
}

void Int32ToUint8Clamped::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void Int32ToUint8Clamped::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  Register result_reg = ToRegister(result());
  DCHECK_EQ(value, result_reg);
  Label min, done;
  __ CompareInt32AndJumpIf(value, 0, kLessThanEqual, &min);
  __ CompareInt32AndJumpIf(value, 255, kLessThanEqual, &done);
  __ Move(result_reg, 255);
  __ Jump(&done, Label::Distance::kNear);
  __ bind(&min);
  __ Move(result_reg, 0);
  __ bind(&done);
}

void Uint32ToUint8Clamped::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void Uint32ToUint8Clamped::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  DCHECK_EQ(value, ToRegister(result()));
  Label done;
  __ CompareInt32AndJumpIf(value, 255, kUnsignedLessThanEqual, &done,
                           Label::Distance::kNear);
  __ Move(value, 255);
  __ bind(&done);
}

void Float64ToUint8Clamped::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}
void Float64ToUint8Clamped::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Register result_reg = ToRegister(result());
  Label min, max, done;
  __ ToUint8Clamped(result_reg, value, &min, &max, &done);
  __ bind(&min);
  __ Move(result_reg, 0);
  __ Jump(&done, Label::Distance::kNear);
  __ bind(&max);
  __ Move(result_reg, 255);
  __ bind(&done);
}

void CheckNumber::SetValueLocationConstraints() { UseRegister(ValueInput()); }
void CheckNumber::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  Label done;
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.AcquireScratch();
  Register value = ToRegister(ValueInput());
  // If {value} is a Smi or a HeapNumber, we're done.
  __ JumpIfSmi(
      value, &done,
      v8_flags.debug_code ? Label::Distance::kFar : Label::Distance::kNear);
  if (mode() == Object::Conversion::kToNumeric) {
    __ LoadMapForCompare(scratch, value);
    __ CompareTaggedRoot(scratch, RootIndex::kHeapNumberMap);
    // Jump to done if it is a HeapNumber.
    __ JumpIf(
        kEqual, &done,
        v8_flags.debug_code ? Label::Distance::kFar : Label::Distance::kNear);
    // Check if it is a BigInt.
    __ CompareTaggedRootAndEmitEagerDeoptIf(
        scratch, RootIndex::kBigIntMap, kNotEqual,
        DeoptimizeReason::kNotANumber, this);
  } else {
    __ CompareMapWithRootAndEmitEagerDeoptIf(
        value, RootIndex::kHeapNumberMap, scratch, kNotEqual,
        DeoptimizeReason::kNotANumber, this);
  }
  __ bind(&done);
}

void CheckedInternalizedString::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
}
void CheckedInternalizedString::GenerateCode(MaglevAssembler* masm,
                                             const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register instance_type = temps.AcquireScratch();
  if (check_type() == CheckType::kOmitHeapObjectCheck) {
    __ AssertNotSmi(object);
  } else {
    __ EmitEagerDeoptIfSmi(this, object, DeoptimizeReason::kWrongMap);
  }
  __ LoadInstanceType(instance_type, object);
  __ RecordComment("Test IsInternalizedString");
  // Go to the slow path if this is a non-string, or a non-internalised string.
  static_assert((kStringTag | kInternalizedTag) == 0);
  ZoneLabelRef done(masm);
  __ TestInt32AndJumpIfAnySet(
      instance_type, kIsNotStringMask | kIsNotInternalizedMask,
      __ MakeDeferredCode(
          [](MaglevAssembler* masm, ZoneLabelRef done,
             CheckedInternalizedString* node, Register object,
             Register instance_type) {
            __ RecordComment("Deferred Test IsThinString");
            // Deopt if this isn't a string.
            __ TestInt32AndJumpIfAnySet(
                instance_type, kIsNotStringMask,
                __ GetDeoptLabel(node, DeoptimizeReason::kWrongMap));
            // Deopt if this isn't a thin string.
            static_assert(base::bits::CountPopulation(kThinStringTagBit) == 1);
            __ TestInt32AndJumpIfAllClear(
                instance_type, kThinStringTagBit,
                __ GetDeoptLabel(node, DeoptimizeReason::kWrongMap));
            // Load internalized string from thin string.
            __ LoadTaggedField(object, object, offsetof(ThinString, actual_));
            if (v8_flags.debug_code) {
              __ RecordComment("DCHECK IsInternalizedString");
              Label checked;
              __ LoadInstanceType(instance_type, object);
              __ TestInt32AndJumpIfAllClear(
                  instance_type, kIsNotStringMask | kIsNotInternalizedMask,
                  &checked);
              __ Abort(AbortReason::kUnexpectedValue);
              __ bind(&checked);
            }
            __ Jump(*done);
          },
          done, this, object, instance_type));
  __ bind(*done);
}

void CheckedNumberOrOddballToUint8Clamped::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineSameAsFirst(this);
  set_double_temporaries_needed(1);
}
void CheckedNumberOrOddballToUint8Clamped::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  Register result_reg = ToRegister(result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_value = temps.AcquireDouble();
  Label is_not_smi, min, max, done;
  // Check if Smi.
  __ JumpIfNotSmi(value, &is_not_smi);
  // If Smi, convert to Int32.
  __ SmiToInt32(value);
  // Clamp.
  __ CompareInt32AndJumpIf(value, 0, kLessThanEqual, &min);
  __ CompareInt32AndJumpIf(value, 255, kGreaterThanEqual, &max);
  __ Jump(&done);
  __ bind(&is_not_smi);
  // Check if HeapNumber or Oddball, deopt otherwise.
  Label* deopt_label =
      __ GetDeoptLabel(this, DeoptimizeReason::kNotANumberOrOddball);
  JumpToFailIfNotHeapNumberOrOddball(masm, value, NodeType::kNumberOrOddball,
                                     deopt_label);
  // ToNumber of an oddball reads its to_number_raw field, which lives at the
  // same offset as HeapNumber::value_, so the same load works for both.
  __ LoadHeapNumberOrOddballValue(double_value, value);
  // Clamp. Note: ToUint8Clamped maps NaN (e.g. ToNumber(undefined)) to 0 via
  // the min path.
  __ ToUint8Clamped(value, double_value, &min, &max, &done);
  __ bind(&min);
  __ Move(result_reg, 0);
  __ Jump(&done, Label::Distance::kNear);
  __ bind(&max);
  __ Move(result_reg, 255);
  __ bind(&done);
}

void StoreFixedArrayElementWithWriteBarrier::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  UseRegister(ValueInput());
  RequireSpecificTemporary(WriteBarrierDescriptor::ObjectRegister());
  RequireSpecificTemporary(WriteBarrierDescriptor::SlotAddressRegister());
}
void StoreFixedArrayElementWithWriteBarrier::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  Register value = ToRegister(ValueInput());
  __ StoreFixedArrayElementWithWriteBarrier(elements, index, value,
                                            register_snapshot());
}

void StoreFixedArrayElementNoWriteBarrier::SetValueLocationConstraints() {
  UseRegister(ElementsInput());
  UseRegister(IndexInput());
  UseRegister(ValueInput());
}
void StoreFixedArrayElementNoWriteBarrier::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register elements = ToRegister(ElementsInput());
  Register index = ToRegister(IndexInput());
  Register value = ToRegister(ValueInput());
  __ StoreFixedArrayElementNoWriteBarrier(elements, index, value);
  __ AssertElidedWriteBarrier(elements, value, register_snapshot());
}

// ---
// Arch agnostic call nodes
// ---

int Call::MaxCallStackArgs() const { return num_args(); }
void Call::SetValueLocationConstraints() {
  using D = CallTrampolineDescriptor;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kFunction));
  UseAny(arg(0));
  for (int i = 1; i < num_args(); i++) {
    UseAny(arg(i));
  }
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
}

void Call::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  __ PushReverse(args());

  uint32_t arg_count = num_args();
  if (target_type_ == TargetType::kAny) {
    switch (receiver_mode_) {
      case ConvertReceiverMode::kNullOrUndefined:
        __ CallBuiltin<Builtin::kCall_ReceiverIsNullOrUndefined>(
            ContextInput(), TargetInput(), arg_count);
        break;
      case ConvertReceiverMode::kNotNullOrUndefined:
        __ CallBuiltin<Builtin::kCall_ReceiverIsNotNullOrUndefined>(
            ContextInput(), TargetInput(), arg_count);
        break;
      case ConvertReceiverMode::kAny:
        __ CallBuiltin<Builtin::kCall_ReceiverIsAny>(ContextInput(),
                                                     TargetInput(), arg_count);
        break;
    }
  } else {
    DCHECK_EQ(TargetType::kJSFunction, target_type_);
    switch (receiver_mode_) {
      case ConvertReceiverMode::kNullOrUndefined:
        __ CallBuiltin<Builtin::kCallFunction_ReceiverIsNullOrUndefined>(
            ContextInput(), TargetInput(), arg_count);
        break;
      case ConvertReceiverMode::kNotNullOrUndefined:
        __ CallBuiltin<Builtin::kCallFunction_ReceiverIsNotNullOrUndefined>(
            ContextInput(), TargetInput(), arg_count);
        break;
      case ConvertReceiverMode::kAny:
        __ CallBuiltin<Builtin::kCallFunction_ReceiverIsAny>(
            ContextInput(), TargetInput(), arg_count);
        break;
    }
  }

  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallForwardVarargs::MaxCallStackArgs() const { return num_args(); }
void CallForwardVarargs::SetValueLocationConstraints() {
  using D = CallTrampolineDescriptor;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kFunction));
  UseAny(arg(0));
  for (int i = 1; i < num_args(); i++) {
    UseAny(arg(i));
  }
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
}

void CallForwardVarargs::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  __ PushReverse(args());
  switch (target_type()) {
    case Call::TargetType::kJSFunction:
      __ CallBuiltin<Builtin::kCallFunctionForwardVarargs>(
          ContextInput(), TargetInput(), num_args(), start_index());
      break;
    case Call::TargetType::kAny:
      __ CallBuiltin<Builtin::kCallForwardVarargs>(
          ContextInput(), TargetInput(), num_args(), start_index());
      break;
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallSelf::MaxCallStackArgs() const {
  int actual_parameter_count = num_args() + 1;
  return std::max(expected_parameter_count_, actual_parameter_count);
}
void CallSelf::SetValueLocationConstraints() {
  UseAny(ReceiverInput());
  for (int i = 0; i < num_args(); i++) {
    UseAny(arg(i));
  }
  UseFixed(TargetInput(), kJavaScriptCallTargetRegister);
  UseFixed(NewTargetInput(), kJavaScriptCallNewTargetRegister);
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
  set_temporaries_needed(1);
}

void CallSelf::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  int actual_parameter_count = num_args() + 1;
  if (actual_parameter_count < expected_parameter_count_) {
    int number_of_undefineds =
        expected_parameter_count_ - actual_parameter_count;
    __ LoadRoot(scratch, RootIndex::kUndefinedValue);
    __ PushReverse(ReceiverInput(), args(),
                   RepeatValue(scratch, number_of_undefineds));
  } else {
    __ PushReverse(ReceiverInput(), args());
  }
  DCHECK_EQ(kContextRegister, ToRegister(ContextInput()));
  DCHECK_EQ(kJavaScriptCallTargetRegister, ToRegister(TargetInput()));
  __ Move(kJavaScriptCallArgCountRegister, actual_parameter_count);
  __ CallSelf();
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallKnownJSFunction::MaxCallStackArgs() const {
  int actual_parameter_count = num_args() + 1;
  return std::max(expected_parameter_count_, actual_parameter_count);
}
void CallKnownJSFunction::SetValueLocationConstraints() {
  UseAny(ReceiverInput());
  for (int i = 0; i < num_args(); i++) {
    UseAny(arg(i));
  }
  UseFixed(TargetInput(), kJavaScriptCallTargetRegister);
  UseFixed(NewTargetInput(), kJavaScriptCallNewTargetRegister);
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
  set_temporaries_needed(1);
}

void CallKnownJSFunction::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  int actual_parameter_count = num_args() + 1;
  if (actual_parameter_count < expected_parameter_count_) {
    int number_of_undefineds =
        expected_parameter_count_ - actual_parameter_count;
    __ LoadRoot(scratch, RootIndex::kUndefinedValue);
    __ PushReverse(ReceiverInput(), args(),
                   RepeatValue(scratch, number_of_undefineds));
  } else {
    __ PushReverse(ReceiverInput(), args());
  }
  // From here on, we're going to do a call, so all registers are valid temps,
  // except for the ones we're going to write. This is needed in case one of the
  // helper methods below wants to use a temp and one of these is in the temp
  // list (in particular, this can happen on arm64 where cp is a temp register
  // by default).
  temps.SetAvailable(AllocatableRegisters<Register>::kRegisters -
                     RegList{kContextRegister, kJavaScriptCallCodeStartRegister,
                             kJavaScriptCallTargetRegister,
                             kJavaScriptCallNewTargetRegister,
                             kJavaScriptCallArgCountRegister});
  DCHECK_EQ(kContextRegister, ToRegister(ContextInput()));
  DCHECK_EQ(kJavaScriptCallTargetRegister, ToRegister(TargetInput()));
  __ Move(kJavaScriptCallArgCountRegister, actual_parameter_count);
  if (builtin_id_ != Builtin::kNoBuiltinId) {
    __ CallJSBuiltin(builtin_id_, expected_parameter_count_);
  } else {
    __ RecordJSDispatchHandle(dispatch_handle_, expected_parameter_count_);
    __ CallJSDispatchEntry(dispatch_handle_, expected_parameter_count_);
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallKnownBuiltin::MaxCallStackArgs() const {
  int actual_parameter_count = num_args() + 1;
  return std::max(expected_parameter_count_, actual_parameter_count);
}
void CallKnownBuiltin::SetValueLocationConstraints() {
  UseAny(ReceiverInput());
  for (int i = 0; i < num_args(); i++) {
    UseAny(arg(i));
  }
  UseFixed(TargetInput(), kJavaScriptCallTargetRegister);
  UseFixed(NewTargetInput(), kJavaScriptCallNewTargetRegister);
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
  set_temporaries_needed(1);
}

void CallKnownBuiltin::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  int actual_parameter_count = num_args() + 1;
  if (actual_parameter_count < expected_parameter_count_) {
    int number_of_undefineds =
        expected_parameter_count_ - actual_parameter_count;
    __ LoadRoot(scratch, RootIndex::kUndefinedValue);
    __ PushReverse(ReceiverInput(), args(),
                   RepeatValue(scratch, number_of_undefineds));
  } else {
    __ PushReverse(ReceiverInput(), args());
  }
  temps.SetAvailable(AllocatableRegisters<Register>::kRegisters -
                     RegList{kContextRegister, kJavaScriptCallCodeStartRegister,
                             kJavaScriptCallTargetRegister,
                             kJavaScriptCallNewTargetRegister,
                             kJavaScriptCallArgCountRegister});
  DCHECK_EQ(kContextRegister, ToRegister(ContextInput()));
  DCHECK_EQ(kJavaScriptCallTargetRegister, ToRegister(TargetInput()));
  __ Move(kJavaScriptCallArgCountRegister, actual_parameter_count);
  __ CallJSBuiltin(builtin_id_, expected_parameter_count_);
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallKnownApiFunction::MaxCallStackArgs() const {
  int actual_parameter_count = num_args() + 1;
  return actual_parameter_count;
}

void CallKnownApiFunction::SetValueLocationConstraints() {
  UseAny(ReceiverInput());
  for (int i = 0; i < num_args(); i++) {
    UseAny(arg(i));
  }

  DefineAsFixed(this, kReturnRegister0);

  if (inline_builtin()) {
    set_temporaries_needed(2);
  }
}

void CallKnownApiFunction::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  __ PushReverse(ReceiverInput(), args());

  if (inline_builtin()) {
    GenerateCallApiCallbackOptimizedInline(masm, state);
    return;
  }

  compiler::JSHeapBroker* broker = masm->compilation_info()->broker();
  ApiFunction function(function_template_info_.callback(broker));
  ExternalReference reference =
      ExternalReference::Create(&function, ExternalReference::DIRECT_API_CALL);

  switch (mode()) {
    case kNoProfiling:
      __ CallBuiltin<Builtin::kCallApiCallbackOptimizedNoProfiling>(
          masm->native_context().object(),  // context
          reference,                        // Api function address
          num_args(),  // actual arguments count not including receiver
          function_template_info_.object()  // function template info
      );
      break;
    case kNoProfilingInlined:
      UNREACHABLE();
    case kGeneric:
      __ CallBuiltin<Builtin::kCallApiCallbackOptimized>(
          masm->native_context().object(),  // context
          reference,                        // Api function address
          num_args(),  // actual arguments count not including receiver
          function_template_info_.object()  // function template info
      );
      break;
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void CallKnownApiFunction::GenerateCallApiCallbackOptimizedInline(
    MaglevAssembler* masm, const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);

  // From here on, we're going to do a call, so all registers are valid temps,
  // except for the ones we're going to write. This is needed in case one of the
  // helper methods below wants to use a temp and one of these is in the temp
  // list (in particular, this can happen on arm64 where cp is a temp register
  // by default).
  temps.SetAvailable(
      kAllocatableGeneralRegisters -
      RegList{
          kContextRegister,
          CallApiCallbackOptimizedDescriptor::ActualArgumentsCountRegister(),
          CallApiCallbackOptimizedDescriptor::FunctionTemplateInfoRegister(),
          CallApiCallbackOptimizedDescriptor::ApiFunctionAddressRegister()});

  Register scratch = temps.Acquire();
  Register undef = temps.Acquire();

  using FCA = FunctionCallbackArguments;
  using ER = ExternalReference;
  using FC = ApiCallbackExitFrameConstants;

  static_assert(FCA::kApiArgsLength == 4);
  static_assert(FCA::ApiArgIndex(FCA::kTargetIndex) == 3);
  static_assert(FCA::ApiArgIndex(FCA::kContextIndex) == 2);
  static_assert(FCA::ApiArgIndex(FCA::kReturnValueIndex) == 1);
  static_assert(FCA::ApiArgIndex(FCA::kIsolateIndex) == 0);

  // Set up v8::FunctionCallbackInfo's Api arguments on the stack as follows:
  //
  //  Current state            |  Target state
  // --------------------------+--------------------------------------------
  //                           |  ...    JS arguments
  //                           |  sp[4]: receiver        <- kReceiverIndex
  //                           |  sp[3]: target          <- kTargetIndex
  //                           |  sp[2]: context         <- kContextIndex
  //  ...    JS arguments      |  sp[1]: undefined       <- kReturnValueIndex
  //  sp[0]: receiver          |  sp[0]: isolate         <- kIsolateIndex
  //

  // We do not inline Api calls cross native context, so native_context()
  // is the context here.
  __ Move(kContextRegister, masm->native_context().object());
  __ StoreRootRelative(IsolateData::topmost_script_having_context_offset(),
                       kContextRegister);

  ASM_CODE_COMMENT_STRING(masm, "inlined CallApiCallbackOptimized builtin");
  __ LoadRoot(undef, RootIndex::kUndefinedValue);
  __ Move(scratch, ER::isolate_address());
  __ Push(function_template_info_.object(),  // kTargetIndex
          kContextRegister,                  // kContextIndex
          undef,                             // kReturnValue
          scratch);                          // kIsolateIndex

  Register api_function_address =
      CallApiCallbackOptimizedDescriptor::ApiFunctionAddressRegister();

  compiler::JSHeapBroker* broker = masm->compilation_info()->broker();
  ApiFunction function(function_template_info_.callback(broker));
  ExternalReference reference =
      ExternalReference::Create(&function, ExternalReference::DIRECT_API_CALL);
  __ Move(api_function_address, reference);

  Label done, call_api_callback_builtin_inline;
  __ Call(&call_api_callback_builtin_inline);
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
  __ Jump(&done);

  //
  // Generate a CallApiCallback builtin inline.
  //
  __ bind(&call_api_callback_builtin_inline);

  FrameScope frame_scope(masm, StackFrame::MANUAL);
  __ EmitEnterExitFrame(FC::getExtraSlotsCountFrom<ExitFrameConstants>(),
                        StackFrame::API_CALLBACK_EXIT, scratch);

  Register fp = __ GetFramePointer();
#ifdef V8_TARGET_ARCH_ARM64
  // LINT.IfChange(Workaround_347741609)
  // This is a workaround for performance regression observed on Apple Silicon
  // (https://crbug.com/347741609): reading argc value after the call via
  //   MemOperand argc_operand = MemOperand(fp, FC::kFCIArgcOffset);
  // is noticeably slower than using sp-based access:
  // TODO(ishell): consider another fix: store argc in C callee saved register
  // instead of stack slot.
  constexpr int kArgcOffsetFromSP =
      FCA::kArgcIndex * kSystemPointerSize +
      // Optional padding that EnterExitFrame() adds to ensure 16-byte stack
      // alignment after reservation of the slot for the return PC.
      ((1 + FC::getExtraSlotsCountFrom<ExitFrameConstants>()) % 2) *
          kSystemPointerSize;
  MemOperand argc_operand = ExitFrameStackSlotOperand(kArgcOffsetFromSP);
  // LINT.ThenChange(/src/builtins/arm64/builtins-arm64.cc:Workaround_347741609)
#else
  // We don't enable this workaround for other configurations because
  // a) it's not possible to convert fp-based encoding to sp-based one:
  //    V8 guarantees stack pointer to be only kSystemPointerSize-aligned,
  //    while C function might require stack pointer to be 16-byte aligned on
  //    certain platforms,
  // b) local experiments on x64 didn't show improvements.
  MemOperand argc_operand = MemOperand(fp, FC::kFCIArgcOffset);
#endif  // V8_TARGET_ARCH_ARM64
  {
    ASM_CODE_COMMENT_STRING(masm, "Initialize v8::FunctionCallbackInfo");
    // kArgcIndex
    __ Move(scratch, num_args());  // not including receiver
    __ Move(argc_operand, scratch);
  }

  Register function_callback_info_arg = kCArgRegs[0];

  __ RecordComment("v8::FunctionCallback's argument.");
  __ LoadAddress(function_callback_info_arg,
                 MemOperand(fp, FC::kFunctionCallbackInfoOffset));

  DCHECK(!AreAliased(api_function_address, function_callback_info_arg));

  MemOperand return_value_operand = MemOperand(fp, FC::kReturnValueOffset);
  const int kSlotsToDropOnReturn = FC::kFunctionCallbackInfoApiArgsLength +
                                   kJSArgcReceiverSlots + num_args();

  const bool with_profiling = false;
  ExternalReference no_thunk_ref;
  Register no_thunk_arg = no_reg;

  const bool handle_interceptor_result = false;
  CallApiFunctionAndReturn(masm, with_profiling, api_function_address,
                           no_thunk_ref, no_thunk_arg, kSlotsToDropOnReturn,
                           nullptr, return_value_operand,
                           handle_interceptor_result);
  __ RecordComment("end of inlined CallApiCallbackOptimized builtin");

  __ bind(&done);
}

int CallBuiltin::MaxCallStackArgs() const {
  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  if (!descriptor.AllowVarArgs()) {
    return descriptor.GetStackParameterCount();
  } else {
    int all_input_count = InputCountWithoutContext() + (has_feedback() ? 2 : 0);
    DCHECK_GE(all_input_count, descriptor.GetRegisterParameterCount());
    return all_input_count - descriptor.GetRegisterParameterCount();
  }
}

void CallBuiltin::SetValueLocationConstraints() {
  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  bool has_context = descriptor.HasContextParameter();
  int i = 0;
  for (; i < InputsInRegisterCount(); i++) {
    UseFixed(input(i), descriptor.GetRegisterParameter(i));
  }
  for (; i < InputCountWithoutContext(); i++) {
    UseAny(input(i));
  }
  if (has_context) {
    UseFixed(input(i), kContextRegister);
  }
  DefineAsFixed(this, kReturnRegister0);
}

template <typename... Args>
void CallBuiltin::PushArguments(MaglevAssembler* masm, Args... extra_args) {
  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  if (descriptor.GetStackArgumentOrder() == StackArgumentOrder::kDefault) {
    // In Default order we cannot have extra args (feedback).
    DCHECK_EQ(sizeof...(extra_args), 0);
    __ Push(stack_args());
  } else {
    DCHECK_EQ(descriptor.GetStackArgumentOrder(), StackArgumentOrder::kJS);
    __ PushReverse(extra_args..., stack_args());
  }
}

void CallBuiltin::PassFeedbackSlotInRegister(MaglevAssembler* masm) {
  DCHECK(has_feedback());
  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  int slot_index = InputCountWithoutContext();
  switch (slot_type()) {
    case kTaggedIndex:
      __ Move(descriptor.GetRegisterParameter(slot_index),
              TaggedIndex::FromIntptr(feedback().index()));
      break;
    case kSmi:
      __ Move(descriptor.GetRegisterParameter(slot_index),
              Smi::FromInt(feedback().index()));
      break;
  }
}

void CallBuiltin::PushFeedbackAndArguments(MaglevAssembler* masm) {
  DCHECK(has_feedback());

  auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin());
  int slot_index = InputCountWithoutContext();
  int vector_index = slot_index + 1;

  // There are three possibilities:
  // 1. Feedback slot and vector are in register.
  // 2. Feedback slot is in register and vector is on stack.
  // 3. Feedback slot and vector are on stack.
  if (vector_index < descriptor.GetRegisterParameterCount()) {
    PassFeedbackSlotInRegister(masm);
    __ Move(descriptor.GetRegisterParameter(vector_index), feedback().vector);
    PushArguments(masm);
  } else if (vector_index == descriptor.GetRegisterParameterCount()) {
    PassFeedbackSlotInRegister(masm);
    DCHECK_EQ(descriptor.GetStackArgumentOrder(), StackArgumentOrder::kJS);
    // Ensure that the builtin only expects the feedback vector on the stack and
    // potentional additional var args are passed through to another builtin.
    // This is required to align the stack correctly (e.g. on arm64).
    DCHECK_EQ(descriptor.GetStackParameterCount(), 1);
    PushArguments(masm);
    __ Push(feedback().vector);
  } else {
    int slot = feedback().index();
    Handle<FeedbackVector> vector = feedback().vector;
    switch (slot_type()) {
      case kTaggedIndex:
        PushArguments(masm, TaggedIndex::FromIntptr(slot), vector);
        break;
      case kSmi:
        PushArguments(masm, Smi::FromInt(slot), vector);
        break;
    }
  }
}

void CallBuiltin::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  if (has_feedback()) {
    PushFeedbackAndArguments(masm);
  } else {
    PushArguments(masm);
  }
  __ CallBuiltin(builtin());
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallRuntime::MaxCallStackArgs() const { return num_args(); }
void CallRuntime::SetValueLocationConstraints() {
  UseFixed(ContextInput(), kContextRegister);
  for (int i = 0; i < num_args(); i++) {
    UseAny(arg(i));
  }
  DefineAsFixed(this, kReturnRegister0);
}
void CallRuntime::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  DCHECK_EQ(ToRegister(ContextInput()), kContextRegister);
  __ Push(args());
  __ CallRuntime(function_id(), num_args());
  // TODO(victorgomes): Not sure if this is needed for all runtime calls.
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

#ifdef V8_COMPRESS_POINTERS
void Throw::MarkTaggedInputsAsDecompressing() {
  if (has_input()) {
    ValueInput().node()->SetTaggedResultNeedsDecompress();
  }
}
#endif

int Throw::MaxCallStackArgs() const { return input_count(); }

void Throw::SetValueLocationConstraints() {
  // `input(0)` is not needed when `has_input()` is false, but we still
  // define it so that the register allocator doesn't need to be special-cased
  // to ignore this specific input. This is a bit wasteful, but given that Throw
  // is anyways going to be slow, wasting a register is not going to make a
  // noticeable difference.

  // Note that we're not using `ValueInput` accessor to avoid the `has_input`
  // DCHECK.
  UseAny(input(0));
}

void Throw::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  if (has_input()) {
    __ Push(ValueInput());
  }
  __ Move(kContextRegister, masm->native_context().object());
  __ CallRuntime(runtime_function(), has_input() ? 1 : 0);
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
  __ Abort(AbortReason::kUnexpectedReturnFromThrow);
}

int CallWithSpread::MaxCallStackArgs() const {
  int argc_no_spread = num_args() - 1;
  using D = CallInterfaceDescriptorFor<Builtin::kCallWithSpread>::type;
  return argc_no_spread + D::GetStackParameterCount();
}
void CallWithSpread::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kCallWithSpread>::type;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kTarget));
  UseFixed(spread(), D::GetRegisterParameter(D::kSpread));
  UseFixed(ContextInput(), kContextRegister);
  for (int i = 0; i < num_args() - 1; i++) {
    UseAny(arg(i));
  }
  DefineAsFixed(this, kReturnRegister0);
}
void CallWithSpread::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  __ CallBuiltin<Builtin::kCallWithSpread>(
      ContextInput(),        // context
      TargetInput(),         // target
      num_args_no_spread(),  // arguments count
      spread(),              // spread
      args_no_spread()       // pushed args
  );

  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int CallWithArrayLike::MaxCallStackArgs() const {
  using D = CallInterfaceDescriptorFor<Builtin::kCallWithArrayLike>::type;
  return D::GetStackParameterCount();
}
void CallWithArrayLike::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<Builtin::kCallWithArrayLike>::type;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kTarget));
  UseAny(ReceiverInput());
  UseFixed(ArgumentsListInput(), D::GetRegisterParameter(D::kArgumentsList));
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
}
void CallWithArrayLike::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  // CallWithArrayLike is a weird builtin that expects a receiver as top of the
  // stack, but doesn't explicitly list it as an extra argument. Push it
  // manually, and assert that there are no other stack arguments.
  static_assert(
      CallInterfaceDescriptorFor<
          Builtin::kCallWithArrayLike>::type::GetStackParameterCount() == 0);
  __ Push(ReceiverInput());
  __ CallBuiltin<Builtin::kCallWithArrayLike>(
      ContextInput(),       // context
      TargetInput(),        // target
      ArgumentsListInput()  // arguments list
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

// ---
// Arch agnostic construct nodes
// ---

int Construct::MaxCallStackArgs() const {
  using D = Construct_WithFeedbackDescriptor;
  return num_args() + D::GetStackParameterCount();
}
void Construct::SetValueLocationConstraints() {
  using D = Construct_WithFeedbackDescriptor;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kTarget));
  UseFixed(NewTargetInput(), D::GetRegisterParameter(D::kNewTarget));
  UseFixed(ContextInput(), kContextRegister);
  for (int i = 0; i < num_args(); i++) {
    UseAny(arg(i));
  }
  DefineAsFixed(this, kReturnRegister0);
}
void Construct::GenerateCode(MaglevAssembler* masm,
                             const ProcessingState& state) {
  __ CallBuiltin<Builtin::kConstruct_WithFeedback>(
      ContextInput(),      // context
      TargetInput(),       // target
      NewTargetInput(),    // new target
      num_args(),          // actual arguments count
      feedback().index(),  // feedback slot
      feedback().vector,   // feedback vector
      args()               // args
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int ConstructWithSpread::MaxCallStackArgs() const {
  int argc_no_spread = num_args() - 1;
  using D = CallInterfaceDescriptorFor<
      Builtin::kConstructWithSpread_WithFeedback>::type;
  return argc_no_spread + D::GetStackParameterCount();
}
void ConstructWithSpread::SetValueLocationConstraints() {
  using D = CallInterfaceDescriptorFor<
      Builtin::kConstructWithSpread_WithFeedback>::type;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kTarget));
  UseFixed(NewTargetInput(), D::GetRegisterParameter(D::kNewTarget));
  UseFixed(ContextInput(), kContextRegister);
  for (int i = 0; i < num_args() - 1; i++) {
    UseAny(arg(i));
  }
  UseFixed(spread(), D::GetRegisterParameter(D::kSpread));
  DefineAsFixed(this, kReturnRegister0);
}
void ConstructWithSpread::GenerateCode(MaglevAssembler* masm,
                                       const ProcessingState& state) {
  __ CallBuiltin<Builtin::kConstructWithSpread_WithFeedback>(
      ContextInput(),                               // context
      TargetInput(),                                // target
      NewTargetInput(),                             // new target
      num_args_no_spread(),                         // actual arguments count
      spread(),                                     // spread
      TaggedIndex::FromIntptr(feedback().index()),  // feedback slot
      feedback().vector,                            // feedback vector
      args_no_spread()                              // args
  );
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

int ConstructForwardVarargs::MaxCallStackArgs() const { return num_args(); }
void ConstructForwardVarargs::SetValueLocationConstraints() {
  using D = ConstructForwardVarargsDescriptor;
  UseFixed(TargetInput(), D::GetRegisterParameter(D::kTarget));
  UseFixed(NewTargetInput(), D::GetRegisterParameter(D::kNewTarget));
  UseAny(arg(0));
  for (int i = 1; i < num_args(); i++) {
    UseAny(arg(i));
  }
  UseFixed(ContextInput(), kContextRegister);
  DefineAsFixed(this, kReturnRegister0);
}

void ConstructForwardVarargs::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  __ PushReverse(args());
  switch (target_type()) {
    case Call::TargetType::kJSFunction:
      __ CallBuiltin<Builtin::kConstructFunctionForwardVarargs>(
          ContextInput(), TargetInput(), NewTargetInput(), num_args(),
          start_index());
      break;
    case Call::TargetType::kAny:
      __ CallBuiltin<Builtin::kConstructForwardVarargs>(
          ContextInput(), TargetInput(), NewTargetInput(), num_args(),
          start_index());
      break;
  }
  masm->DefineExceptionHandlerAndLazyDeoptPoint(this);
}

void SetPendingMessage::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}

void SetPendingMessage::GenerateCode(MaglevAssembler* masm,
                                     const ProcessingState& state) {
  Register new_message = ToRegister(ValueInput());
  Register return_value = ToRegister(result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.AcquireScratch();
  MemOperand pending_message_operand = __ ExternalReferenceAsOperand(
      ExternalReference::address_of_pending_message(masm->isolate()), scratch);
  if (new_message != return_value) {
    __ Move(return_value, pending_message_operand);
    __ Move(pending_message_operand, new_message);
  } else {
    __ Move(scratch, pending_message_operand);
    __ Move(pending_message_operand, new_message);
    __ Move(return_value, scratch);
  }
}

namespace {

template <typename NodeT>
void GenerateTransitionElementsKind(
    MaglevAssembler* masm, NodeT* node, Register object, Register map,
    Register scratch, base::Vector<const compiler::MapRef> transition_sources,
    const compiler::MapRef transition_target, ZoneLabelRef done,
    std::optional<Register> result_opt, bool decompress_result = false) {
  DCHECK(!compiler::AnyMapIsHeapNumber(transition_sources));
  DCHECK(!IsHeapNumberMap(*transition_target.object()));

  for (const compiler::MapRef transition_source : transition_sources) {
    bool is_simple = IsSimpleMapChangeTransition(
        transition_source.elements_kind(), transition_target.elements_kind());

    // TODO(leszeks): If there are a lot of transition source maps, move the
    // source into a register and share the deferred code between maps.
    __ CompareTaggedAndJumpIf(
        map, transition_source.object(), kEqual,
        __ MakeDeferredCode(
            [](MaglevAssembler* masm, Register object, Register scratch,
               RegisterSnapshot register_snapshot,
               compiler::MapRef transition_target, bool is_simple,
               ZoneLabelRef done, std::optional<Register> result_opt,
               bool decompress_result) {
              if (is_simple) {
                __ MoveTagged(scratch, transition_target.object());
                __ StoreTaggedFieldWithWriteBarrier(
                    object, offsetof(HeapObject, map_), scratch,
                    register_snapshot, MaglevAssembler::kValueIsCompressed,
                    MaglevAssembler::kValueCannotBeSmi);
              } else {
                SaveRegisterStateForCall save_state(masm, register_snapshot);
                __ Push(object, transition_target.object());
                __ Move(kContextRegister, masm->native_context().object());
                __ CallRuntime(Runtime::kTransitionElementsKind);
                save_state.DefineSafepoint();
              }
              if (result_opt) {
                if (decompress_result) {
                  __ Move(*result_opt, transition_target.object());
                } else {
                  __ MoveTagged(*result_opt, transition_target.object());
                }
              }
              __ Jump(*done);
            },
            object, scratch, node->register_snapshot(), transition_target,
            is_simple, done, result_opt, decompress_result));
  }
}

}  // namespace

int TransitionElementsKind::MaxCallStackArgs() const {
  return std::max(WriteBarrierDescriptor::GetStackParameterCount(), 2);
}

void TransitionElementsKind::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  UseRegister(MapInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
}

void TransitionElementsKind::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  Register map = ToRegister(MapInput());
  Register result_register = ToRegister(result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  ZoneLabelRef done(masm);

  __ AssertNotSmi(object);
  GenerateTransitionElementsKind(
      masm, this, object, map, scratch, base::VectorOf(transition_sources_),
      transition_target_, done, result_register, decompresses_tagged_result());
  // No transition happened, return the original map.
  __ Move(result_register, map);
  __ Jump(*done);
  __ bind(*done);
}

int TransitionElementsKindOrCheckMap::MaxCallStackArgs() const {
  return std::max(WriteBarrierDescriptor::GetStackParameterCount(), 2);
}

void TransitionElementsKindOrCheckMap::SetValueLocationConstraints() {
  UseRegister(ObjectInput());
  UseRegister(MapInput());
  set_temporaries_needed(1);
}

void TransitionElementsKindOrCheckMap::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register object = ToRegister(ObjectInput());
  Register map = ToRegister(MapInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  ZoneLabelRef done(masm);

  __ CompareTaggedAndJumpIf(map, transition_target_.object(), kEqual, *done);

  GenerateTransitionElementsKind(masm, this, object, map, scratch,
                                 base::VectorOf(transition_sources_),
                                 transition_target_, done, {});
  // If we didn't jump to 'done' yet, the transition failed.
  __ EmitEagerDeopt(this, DeoptimizeReason::kWrongMap);
  __ bind(*done);
}

void CheckTypedArrayValid::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_temporaries_needed(1);
}

void CheckTypedArrayValid::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register object = ToRegister(ValueInput());
  Register scratch = temps.Acquire();
  __ DeoptIfBufferNotValid(object, scratch, access_mode(), this);
}

void GetContinuationPreservedEmbedderData::SetValueLocationConstraints() {
  DefineAsRegister(this);
}

void GetContinuationPreservedEmbedderData::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register result = ToRegister(this->result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  MemOperand reference = __ ExternalReferenceAsOperand(
      IsolateFieldId::kContinuationPreservedEmbedderData);
  __ Move(result, reference);
}

void SetContinuationPreservedEmbedderData::SetValueLocationConstraints() {
  UseRegister(DataInput());
}

void SetContinuationPreservedEmbedderData::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register data = ToRegister(DataInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  MemOperand reference = __ ExternalReferenceAsOperand(
      IsolateFieldId::kContinuationPreservedEmbedderData);
  __ Move(reference, data);
}

int FulfillPromise::MaxCallStackArgs() const { return 0; }

void FulfillPromise::SetValueLocationConstraints() {
  using D = FulfillPromiseDescriptor;
  UseFixed(PromiseInput(), D::GetRegisterParameter(D::kPromise));
  UseFixed(ValueInput(), D::GetRegisterParameter(D::kValue));
}
void FulfillPromise::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
  __ Move(kContextRegister, masm->native_context().object());
  __ CallBuiltin(Builtin::kFulfillPromise);
}
namespace {

template <typename ResultReg>
void GenerateTypedArrayLoadFromDataPointer(MaglevAssembler* masm,
                                           Register data_pointer,
                                           Register index, ResultReg result_reg,
                                           ElementsKind kind) {
  int element_size = ElementsKindToByteSize(kind);
  MemOperand operand =
      __ TypedArrayElementOperand(data_pointer, index, element_size);
  if constexpr (std::is_same_v<ResultReg, Register>) {
    if (IsSignedIntTypedArrayElementsKind(kind)) {
      __ LoadSignedField(result_reg, operand, element_size);
    } else {
      DCHECK(IsUnsignedIntTypedArrayElementsKind(kind));
      __ LoadUnsignedField(result_reg, operand, element_size);
    }
  } else {
#ifdef DEBUG
    bool result_reg_is_double = std::is_same_v<ResultReg, DoubleRegister>;
    DCHECK(result_reg_is_double);
    DCHECK(IsFloatTypedArrayElementsKind(kind));
#endif
    switch (kind) {
      case FLOAT16_ELEMENTS:
        __ LoadFloat16(result_reg, operand);
        break;
      case FLOAT32_ELEMENTS:
        __ LoadFloat32(result_reg, operand);
        break;
      case FLOAT64_ELEMENTS:
        __ LoadFloat64(result_reg, operand);
        break;
      default:
        UNREACHABLE();
    }
  }
}

void RetainConstantTypedArrayBuffer(MaglevAssembler* masm,
                                    compiler::JSTypedArrayRef typed_array) {
  // The constant typed array comes from a constant-folded source (property
  // cell, const field, ...) which holds it strongly, and the code depends on
  // that source not changing. So the typed array and the buffer behind the
  // embedded data pointer cannot die while this code is valid. Embed both
  // anyway as defense in depth: with these weak references, the code is
  // deoptimized when the typed array or its buffer dies.
  masm->code_gen_state()->Retain(typed_array.object());
  masm->code_gen_state()->Retain(
      typed_array.buffer(masm->compilation_info()->broker()).object());
}

template <typename ResultReg>
void GenerateTypedArrayLoad(MaglevAssembler* masm, Register object,
                            Register index, ResultReg result_reg,
                            ElementsKind kind) {
  __ AssertNotSmi(object);
  if (v8_flags.debug_code) {
    MaglevAssembler::TemporaryRegisterScope temps(masm);
    __ AssertObjectType(object, JS_TYPED_ARRAY_TYPE,
                        AbortReason::kUnexpectedValue);
  }

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  Register data_pointer = scratch;
  // TODO(victorgomes): Consider hoisting array data pointer.
  __ BuildTypedArrayDataPointer(data_pointer, object);

  GenerateTypedArrayLoadFromDataPointer(masm, data_pointer, index, result_reg,
                                        kind);
}

template <typename ResultReg>
void GenerateConstantTypedArrayLoad(MaglevAssembler* masm,
                                    compiler::JSTypedArrayRef typed_array,
                                    Register index, ResultReg result_reg,
                                    ElementsKind kind) {
  RetainConstantTypedArrayBuffer(masm, typed_array);

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register data_pointer = temps.Acquire();
  __ Move(data_pointer, reinterpret_cast<intptr_t>(typed_array.data_ptr()));

  GenerateTypedArrayLoadFromDataPointer(masm, data_pointer, index, result_reg,
                                        kind);
}

template <typename ValueReg>
void GenerateTypedArrayStoreToDataPointer(MaglevAssembler* masm,
                                          Register data_pointer, Register index,
                                          ValueReg value, ElementsKind kind) {
  int element_size = ElementsKindToByteSize(kind);
  MemOperand operand =
      __ TypedArrayElementOperand(data_pointer, index, element_size);
  if constexpr (std::is_same_v<ValueReg, Register>) {
    __ StoreField(operand, value, element_size);
  } else {
#ifdef DEBUG
    bool value_is_double = std::is_same_v<ValueReg, DoubleRegister>;
    DCHECK(value_is_double);
    DCHECK(IsFloatTypedArrayElementsKind(kind));
#endif
    switch (kind) {
      case FLOAT16_ELEMENTS:
        __ StoreFloat16(operand, value);
        break;
      case FLOAT32_ELEMENTS:
        __ StoreFloat32(operand, value);
        break;
      case FLOAT64_ELEMENTS:
        __ StoreFloat64(operand, value);
        break;
      default:
        UNREACHABLE();
    }
  }
}

template <typename ValueReg>
void GenerateTypedArrayStore(MaglevAssembler* masm, Register object,
                             Register index, ValueReg value,
                             ElementsKind kind) {
  __ AssertNotSmi(object);
  if (v8_flags.debug_code) {
    MaglevAssembler::TemporaryRegisterScope temps(masm);
    __ AssertObjectType(object, JS_TYPED_ARRAY_TYPE,
                        AbortReason::kUnexpectedValue);
  }

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  Register data_pointer = scratch;
  __ BuildTypedArrayDataPointer(data_pointer, object);

  GenerateTypedArrayStoreToDataPointer(masm, data_pointer, index, value, kind);
}

template <typename ValueReg>
void GenerateConstantTypedArrayStore(MaglevAssembler* masm,
                                     compiler::JSTypedArrayRef typed_array,
                                     Register index, ValueReg value,
                                     ElementsKind elements_kind) {
  RetainConstantTypedArrayBuffer(masm, typed_array);

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register data_pointer = temps.Acquire();

  __ Move(data_pointer, reinterpret_cast<intptr_t>(typed_array.data_ptr()));
  GenerateTypedArrayStoreToDataPointer(masm, data_pointer, index, value,
                                       elements_kind);
}

}  // namespace

#define DEF_LOAD_TYPED_ARRAY(Name, ResultReg, ToResultReg)                   \
  void Name::SetValueLocationConstraints() {                                 \
    UseRegister(ObjectInput());                                              \
    UseRegister(IndexInput());                                               \
    DefineAsRegister(this);                                                  \
    set_temporaries_needed(1);                                               \
  }                                                                          \
  void Name::GenerateCode(MaglevAssembler* masm,                             \
                          const ProcessingState& state) {                    \
    Register index = ToRegister(IndexInput());                               \
    ResultReg result_reg = ToResultReg(result());                            \
                                                                             \
    Register object = ToRegister(ObjectInput());                             \
    GenerateTypedArrayLoad(masm, object, index, result_reg, elements_kind_); \
  }

DEF_LOAD_TYPED_ARRAY(LoadSignedIntTypedArrayElement, Register, ToRegister)

DEF_LOAD_TYPED_ARRAY(LoadUnsignedIntTypedArrayElement, Register, ToRegister)

DEF_LOAD_TYPED_ARRAY(LoadDoubleTypedArrayElement, DoubleRegister,
                     ToDoubleRegister)
#undef DEF_LOAD_TYPED_ARRAY

#define DEF_LOAD_CONSTANT_TYPED_ARRAY(Name, ResultReg, ToResultReg)        \
  void Name::SetValueLocationConstraints() {                               \
    UseRegister(IndexInput());                                             \
    DefineAsRegister(this);                                                \
    set_temporaries_needed(1);                                             \
  }                                                                        \
  void Name::GenerateCode(MaglevAssembler* masm,                           \
                          const ProcessingState& state) {                  \
    Register index = ToRegister(IndexInput());                             \
    ResultReg result_reg = ToResultReg(result());                          \
    GenerateConstantTypedArrayLoad(masm, typed_array(), index, result_reg, \
                                   elements_kind_);                        \
  }

DEF_LOAD_CONSTANT_TYPED_ARRAY(LoadSignedIntConstantTypedArrayElement, Register,
                              ToRegister)

DEF_LOAD_CONSTANT_TYPED_ARRAY(LoadUnsignedIntConstantTypedArrayElement,
                              Register, ToRegister)

DEF_LOAD_CONSTANT_TYPED_ARRAY(LoadDoubleConstantTypedArrayElement,
                              DoubleRegister, ToDoubleRegister)
#undef DEF_LOAD_CONSTANT_TYPED_ARRAY

#define DEF_STORE_TYPED_ARRAY(Name, ValueReg, ToValueReg)                \
  void Name::SetValueLocationConstraints() {                             \
    UseRegister(ObjectInput());                                          \
    UseRegister(IndexInput());                                           \
    UseRegister(ValueInput());                                           \
    set_temporaries_needed(                                              \
        1 + (elements_kind_ == FLOAT16_ELEMENTS                          \
                 ? MaglevAssembler::StoreFloat16GeneralTemporaryCount()  \
                 : 0));                                                  \
    set_double_temporaries_needed(                                       \
        elements_kind_ == FLOAT16_ELEMENTS                               \
            ? MaglevAssembler::StoreFloat16DoubleTemporaryCount()        \
            : 0);                                                        \
  }                                                                      \
  void Name::GenerateCode(MaglevAssembler* masm,                         \
                          const ProcessingState& state) {                \
    Register index = ToRegister(IndexInput());                           \
    ValueReg value = ToValueReg(ValueInput());                           \
    Register object = ToRegister(ObjectInput());                         \
    GenerateTypedArrayStore(masm, object, index, value, elements_kind_); \
  }

DEF_STORE_TYPED_ARRAY(StoreIntTypedArrayElement, Register, ToRegister)

DEF_STORE_TYPED_ARRAY(StoreDoubleTypedArrayElement, DoubleRegister,
                      ToDoubleRegister)
#undef DEF_STORE_TYPED_ARRAY

#define DEF_STORE_CONSTANT_TYPED_ARRAY(Name, ValueReg, ToValueReg)      \
  void Name::SetValueLocationConstraints() {                            \
    UseRegister(IndexInput());                                          \
    UseRegister(ValueInput());                                          \
    set_temporaries_needed(                                             \
        1 + (elements_kind_ == FLOAT16_ELEMENTS                         \
                 ? MaglevAssembler::StoreFloat16GeneralTemporaryCount() \
                 : 0));                                                 \
    set_double_temporaries_needed(                                      \
        elements_kind_ == FLOAT16_ELEMENTS                              \
            ? MaglevAssembler::StoreFloat16DoubleTemporaryCount()       \
            : 0);                                                       \
  }                                                                     \
  void Name::GenerateCode(MaglevAssembler* masm,                        \
                          const ProcessingState& state) {               \
    Register index = ToRegister(IndexInput());                          \
    ValueReg value = ToValueReg(ValueInput());                          \
    GenerateConstantTypedArrayStore(masm, typed_array(), index, value,  \
                                    elements_kind_);                    \
  }

DEF_STORE_CONSTANT_TYPED_ARRAY(StoreIntConstantTypedArrayElement, Register,
                               ToRegister)

DEF_STORE_CONSTANT_TYPED_ARRAY(StoreDoubleConstantTypedArrayElement,
                               DoubleRegister, ToDoubleRegister)
#undef DEF_STORE_CONSTANT_TYPED_ARRAY

void LoadDataViewByteLength::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}

void LoadDataViewByteLength::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  Register return_value = ToRegister(result());

  if (v8_flags.debug_code) {
    __ AssertNotSmi(object);
    __ AssertObjectType(object, InstanceType::JS_DATA_VIEW_TYPE,
                        AbortReason::kUnexpectedValue);
  }

  // Normal DataView (backed by AB / SAB) or non-length tracking backed by GSAB.
  __ LoadBoundedSizeFromObject(return_value, object,
                               offsetof(JSArrayBufferView, raw_byte_length_));
}

void LoadDataViewDataPointer::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
}

void LoadDataViewDataPointer::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  Register return_value = ToRegister(result());

  if (v8_flags.debug_code) {
    __ AssertNotSmi(object);
    __ AssertObjectType(object, InstanceType::JS_DATA_VIEW_TYPE,
                        AbortReason::kUnexpectedValue);
  }
  __ LoadExternalPointerField(
      return_value,
      FieldMemOperand(object,
                      offsetof(JSDataViewOrRabGsabDataView, data_pointer_)));
}

// ---
// Arch agnostic control nodes
// ---

void Jump::SetValueLocationConstraints() {}
void Jump::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  // Avoid emitting a jump to the next block.
  if (target() != state.next_block()) {
    __ Jump(target()->label());
  }
}

void CheckpointedJump::SetValueLocationConstraints() { UNREACHABLE(); }
void CheckpointedJump::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  UNREACHABLE();
}

void JumpLoop::SetValueLocationConstraints() {}
void JumpLoop::GenerateCode(MaglevAssembler* masm,
                            const ProcessingState& state) {
  __ Jump(target()->label());
}

void BranchIfSmi::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
}
void BranchIfSmi::GenerateCode(MaglevAssembler* masm,
                               const ProcessingState& state) {
  // Mirrors Branch(Condition, ...) fallthrough handling, but goes through
  // JumpIfSmi/JumpIfNotSmi so arm64 can use tbz/tbnz instead of tst+b.cond.
  Register value = ToRegister(ConditionInput());
  BasicBlock* next_block = state.next_block();
  bool fallthrough_when_true = if_true() == next_block;
  bool fallthrough_when_false = if_false() == next_block;
  if (fallthrough_when_false) {
    if (fallthrough_when_true) {
      // If both paths are a fallthrough, do nothing. This case is
      // reachable: edge splitting keeps branch targets distinct in the
      // graph, but codegen jump threading (RealJumpTarget) can redirect
      // both targets to the same block.
      DCHECK_EQ(if_true(), if_false());
      return;
    }
    // Jump over the false block if true, otherwise fall through into it.
    __ JumpIfSmi(value, if_true()->label());
  } else {
    // Jump to the false block if true.
    __ JumpIfNotSmi(value, if_false()->label());
    // Jump to the true block if it's not the next block.
    if (!fallthrough_when_true) {
      __ Jump(if_true()->label());
    }
  }
}

void BranchIfRootConstant::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
}
void BranchIfRootConstant::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  __ Branch(__ IsRootConstant(ConditionInput(), root_index()), if_true(),
            if_false(), state.next_block());
}

void BranchIfToBooleanTrue::SetValueLocationConstraints() {
  // TODO(victorgomes): consider using any input instead.
  UseRegister(ConditionInput());
}
void BranchIfToBooleanTrue::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  // BasicBlocks are zone allocated and so safe to be casted to ZoneLabelRef.
  ZoneLabelRef true_label =
      ZoneLabelRef::UnsafeFromLabelPointer(if_true()->label());
  ZoneLabelRef false_label =
      ZoneLabelRef::UnsafeFromLabelPointer(if_false()->label());
  bool fallthrough_when_true = (if_true() == state.next_block());
  __ ToBoolean(ToRegister(ConditionInput()), check_type(), true_label,
               false_label, fallthrough_when_true);
}

void BranchIfInt32ToBooleanTrue::SetValueLocationConstraints() {
  // TODO(victorgomes): consider using any input instead.
  UseRegister(ConditionInput());
}
void BranchIfInt32ToBooleanTrue::GenerateCode(MaglevAssembler* masm,
                                              const ProcessingState& state) {
  __ CompareInt32AndBranch(ToRegister(ConditionInput()), 0, kNotEqual,
                           if_true(), if_false(), state.next_block());
}

void BranchIfInt32BitwiseAndNonZero::SetValueLocationConstraints() {
  UseRegister(ValueInput());
}
void BranchIfInt32BitwiseAndNonZero::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  Register value = ToRegister(ValueInput());
  BasicBlock* next_block = state.next_block();
  if (if_true() == next_block) {
    // The true target is the fallthrough: branch to the false target when no
    // masked bit is set, i.e. when (value & mask) == 0.
    __ TestInt32AndJumpIfAllClear(value, mask_, if_false()->label());
  } else {
    __ TestInt32AndJumpIfAnySet(value, mask_, if_true()->label());
    if (if_false() != next_block) {
      __ Jump(if_false()->label());
    }
  }
}

void BranchIfIntPtrToBooleanTrue::SetValueLocationConstraints() {
  // TODO(victorgomes): consider using any input instead.
  UseRegister(ConditionInput());
}
void BranchIfIntPtrToBooleanTrue::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  __ CompareIntPtrAndBranch(ToRegister(ConditionInput()), 0, kNotEqual,
                            if_true(), if_false(), state.next_block());
}

void BranchIfFloat64ToBooleanTrue::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
  set_double_temporaries_needed(1);
}
void BranchIfFloat64ToBooleanTrue::GenerateCode(MaglevAssembler* masm,
                                                const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_scratch = temps.AcquireDouble();

  __ Move(double_scratch, 0.0);
  __ CompareFloat64AndBranch(ToDoubleRegister(ConditionInput()), double_scratch,
                             kEqual, if_false(), if_true(), state.next_block(),
                             if_false());
}

void BranchIfHoleyFloat64ToBooleanTrue::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
  set_double_temporaries_needed(1);
}
void BranchIfHoleyFloat64ToBooleanTrue::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  DoubleRegister double_scratch = temps.AcquireDouble();

  __ Move(double_scratch, 0.0);
  __ CompareFloat64AndBranch(ToDoubleRegister(ConditionInput()), double_scratch,
                             kEqual, if_false(), if_true(), state.next_block(),
                             if_false());
}

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
void BranchIfFloat64IsUndefinedOrHole::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
  set_temporaries_needed(1);
}
void BranchIfFloat64IsUndefinedOrHole::GenerateCode(
    MaglevAssembler* masm, const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  DoubleRegister input = ToDoubleRegister(ConditionInput());
  // See MaglevAssembler::Branch.
  bool fallthrough_when_true = if_true() == state.next_block();
  bool fallthrough_when_false = if_false() == state.next_block();
  if (fallthrough_when_false && fallthrough_when_true) {
    // If both paths are a fallthrough, do nothing.
    DCHECK_EQ(if_true(), if_false());
    return;
  }
  // TODO(nicohartmann): Consider providing a combined JumpIfUndefinedOrHoleNan.
  // Jump over the false block if true, otherwise fall through into it.
  __ JumpIfUndefinedNan(input, scratch, if_true()->label(), Label::kFar);
  if (fallthrough_when_false) {
    __ JumpIfHoleNan(input, scratch, if_true()->label(), Label::kFar);
  } else {
    // Jump to the false block if true.
    __ JumpIfNotHoleNan(input, scratch, if_false()->label(), Label::kFar);
    // Jump to the true block if it's not the next block.
    if (!fallthrough_when_true) {
      __ Jump(if_true()->label(), Label::kFar);
    }
  }
}
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

void BranchIfFloat64IsHole::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
  set_temporaries_needed(1);
}
void BranchIfFloat64IsHole::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  DoubleRegister input = ToDoubleRegister(ConditionInput());
  // See MaglevAssembler::Branch.
  bool fallthrough_when_true = if_true() == state.next_block();
  bool fallthrough_when_false = if_false() == state.next_block();
  if (fallthrough_when_false) {
    if (fallthrough_when_true) {
      // If both paths are a fallthrough, do nothing.
      DCHECK_EQ(if_true(), if_false());
      return;
    }
    // Jump over the false block if true, otherwise fall through into it.
    __ JumpIfHoleNan(input, scratch, if_true()->label(), Label::kFar);
  } else {
    // Jump to the false block if true.
    __ JumpIfNotHoleNan(input, scratch, if_false()->label(), Label::kFar);
    // Jump to the true block if it's not the next block.
    if (!fallthrough_when_true) {
      __ Jump(if_true()->label(), Label::kFar);
    }
  }
}

#ifdef V8_ENABLE_UNDEFINED_DOUBLE

void HoleyFloat64IsUndefinedOrHole::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
}
void HoleyFloat64IsUndefinedOrHole::GenerateCode(MaglevAssembler* masm,
                                                 const ProcessingState& state) {
  ZoneLabelRef if_undefined_or_hole(masm);
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Label done;
  // TODO(nicohartmann): Consider using a combined JumpIfUndefinedOrHoleNan.
  __ JumpIfUndefinedNan(value, scratch, *if_undefined_or_hole, Label::kNear);
  __ JumpIfHoleNan(value, scratch, *if_undefined_or_hole, Label::kNear);
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);
  __ Jump(&done);
  __ bind(*if_undefined_or_hole);
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ bind(&done);
}

#else

void HoleyFloat64IsHole::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  DefineAsRegister(this);
  set_temporaries_needed(1);
}
void HoleyFloat64IsHole::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  DoubleRegister value = ToDoubleRegister(ValueInput());
  Label done, if_not_hole;
  __ JumpIfNotHoleNan(value, scratch, &if_not_hole, Label::kNear);
  __ LoadRoot(ToRegister(result()), RootIndex::kTrueValue);
  __ Jump(&done);
  __ bind(&if_not_hole);
  __ LoadRoot(ToRegister(result()), RootIndex::kFalseValue);
  __ bind(&done);
}

#endif  // V8_ENABLE_UNDEFINED_DOUBLE

void BranchIfFloat64IsNan::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
}
void BranchIfFloat64IsNan::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  DoubleRegister input = ToDoubleRegister(ConditionInput());
  // See MaglevAssembler::Branch.
  bool fallthrough_when_true = if_true() == state.next_block();
  bool fallthrough_when_false = if_false() == state.next_block();
  if (fallthrough_when_false) {
    if (fallthrough_when_true) {
      // If both paths are a fallthrough, do nothing.
      DCHECK_EQ(if_true(), if_false());
      return;
    }
    __ JumpIfNan(input, if_true()->label(), Label::kFar);
  } else {
    __ JumpIfNotNan(input, if_false()->label(), Label::kFar);
    if (!fallthrough_when_true) {
      __ Jump(if_true()->label(), Label::kFar);
    }
  }
}

void BranchIfFloat64Compare::SetValueLocationConstraints() {
  UseRegister(LeftInput());
  UseRegister(RightInput());
}
void BranchIfFloat64Compare::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  DoubleRegister left = ToDoubleRegister(LeftInput());
  DoubleRegister right = ToDoubleRegister(RightInput());
  __ CompareFloat64AndBranch(left, right, ConditionForFloat64(operation_),
                             if_true(), if_false(), state.next_block(),
                             if_false());
}

void BranchIfReferenceEqual::SetValueLocationConstraints() {
  UseRegisterOrSmiImmediateForEquality(LeftInput(), RightInput());
}
void BranchIfReferenceEqual::GenerateCode(MaglevAssembler* masm,
                                          const ProcessingState& state) {
  if (auto imm = TryGetSmiImmediateForEquality(LeftInput(), RightInput())) {
    __ CompareTaggedAndBranch(imm->reg, imm->value, kEqual, if_true(),
                              if_false(), state.next_block());
    return;
  }
  Register left = ToRegister(LeftInput());
  Register right = ToRegister(RightInput());
  __ CmpTagged(left, right);
  __ Branch(kEqual, if_true(), if_false(), state.next_block());
}

void BranchIfTypedArrayBounds::SetValueLocationConstraints() {
  UseRegister(IndexInput());
  UseRegister(LengthInput());
#ifdef V8_TARGET_ARCH_64_BIT
  set_temporaries_needed(1);
#endif
}

void BranchIfTypedArrayBounds::GenerateCode(MaglevAssembler* masm,
                                            const ProcessingState& state) {
  Register index = ToRegister(IndexInput());
  Register length = ToRegister(LengthInput());

#ifdef V8_TARGET_ARCH_64_BIT
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register index_ext = temps.Acquire();
  __ SignExtend32To64Bits(index_ext, index);
  __ CompareIntPtrAndJumpIf(index_ext, length, kUnsignedLessThan,
                            if_true()->label());
#else
  __ CompareIntPtrAndJumpIf(index, length, kUnsignedLessThan,
                            if_true()->label());
#endif

  auto* next_block = state.next_block();
  if (if_false() != next_block) {
    __ Jump(if_false()->label());
  }
}

void BranchIfInt32Compare::SetValueLocationConstraints() {
  UseRegisterOrImmediate(LeftInput(), RightInput());
}
void BranchIfInt32Compare::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  __ CompareInt32AndBranch(LeftInput(), RightInput(), ConditionFor(operation_),
                           if_true(), if_false(), state.next_block());
}

void BranchIfUint32Compare::SetValueLocationConstraints() {
  UseRegisterOrImmediate(LeftInput(), RightInput());
}
void BranchIfUint32Compare::GenerateCode(MaglevAssembler* masm,
                                         const ProcessingState& state) {
  __ CompareInt32AndBranch(LeftInput(), RightInput(),
                           UnsignedConditionFor(operation_), if_true(),
                           if_false(), state.next_block());
}

void BranchIfUndefinedOrNull::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
}
void BranchIfUndefinedOrNull::GenerateCode(MaglevAssembler* masm,
                                           const ProcessingState& state) {
  Register value = ToRegister(ConditionInput());
  __ JumpIfRoot(value, RootIndex::kUndefinedValue, if_true()->label());
  __ JumpIfRoot(value, RootIndex::kNullValue, if_true()->label());
  auto* next_block = state.next_block();
  if (if_false() != next_block) {
    __ Jump(if_false()->label());
  }
}

void BranchIfUndetectable::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
  set_temporaries_needed(1);
}
void BranchIfUndetectable::GenerateCode(MaglevAssembler* masm,
                                        const ProcessingState& state) {
  Register value = ToRegister(ConditionInput());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  auto* next_block = state.next_block();
  if (next_block == if_true() || next_block != if_false()) {
    __ JumpIfNotUndetectable(value, scratch, check_type(), if_false()->label());
    if (next_block != if_true()) {
      __ Jump(if_true()->label());
    }
  } else {
    __ JumpIfUndetectable(value, scratch, check_type(), if_true()->label());
  }
}

void TestUndetectable::SetValueLocationConstraints() {
  UseRegister(ValueInput());
  set_temporaries_needed(1);
  DefineAsRegister(this);
}
void TestUndetectable::GenerateCode(MaglevAssembler* masm,
                                    const ProcessingState& state) {
  Register object = ToRegister(ValueInput());
  Register return_value = ToRegister(result());
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();

  Label return_false, done;
  __ JumpIfNotUndetectable(object, scratch, check_type(), &return_false,
                           Label::kNear);

  __ LoadRoot(return_value, RootIndex::kTrueValue);
  __ Jump(&done, Label::kNear);

  __ bind(&return_false);
  __ LoadRoot(return_value, RootIndex::kFalseValue);

  __ bind(&done);
}

void BranchIfTypeOf::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
#ifdef V8_TARGET_ARCH_ARM
  set_temporaries_needed(1);
#endif
}
void BranchIfTypeOf::GenerateCode(MaglevAssembler* masm,
                                  const ProcessingState& state) {
#ifdef V8_TARGET_ARCH_ARM
  // Arm32 needs one extra scratch register for TestTypeOf, so take a maglev
  // temporary and allow it to be used as a macro assembler scratch register.
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  temps.IncludeScratch(temps.Acquire());
#endif
  Register object = ToRegister(ConditionInput());
  BasicBlock* next_block = state.next_block();
  __ TestTypeOf(object, literal(), if_true()->label(), Label::kFar,
                next_block == if_true(), if_false()->label(), Label::kFar,
                next_block == if_false());
}

void BranchIfJSReceiver::SetValueLocationConstraints() {
  UseRegister(ConditionInput());
}
void BranchIfJSReceiver::GenerateCode(MaglevAssembler* masm,
                                      const ProcessingState& state) {
  Register value = ToRegister(ConditionInput());
  __ JumpIfSmi(value, if_false()->label());
  __ JumpIfJSAnyIsNotPrimitive(value, if_true()->label());
  __ Jump(if_false()->label());
}

void Switch::SetValueLocationConstraints() {
  UseAndClobberRegister(ValueInput());
  set_temporaries_needed(1);
}
void Switch::GenerateCode(MaglevAssembler* masm, const ProcessingState& state) {
  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.Acquire();
  std::unique_ptr<Label*[]> labels = std::make_unique<Label*[]>(size());
  for (int i = 0; i < size(); i++) {
    BasicBlock* block = (targets())[i].block_ptr();
    block->set_start_block_of_switch_case(true);
    labels[i] = block->label();
  }
  Register val = ToRegister(ValueInput());
  // Switch requires {val} (the switch's condition) to be 64-bit, but maglev
  // usually manipulates/creates 32-bit integers. We thus sign-extend {val} to
  // 64-bit to have the correct value for negative numbers.
  __ SignExtend32To64Bits(val, val);
  __ Switch(scratch, val, value_base(), labels.get(), size());
  if (has_fallthrough()) {
    // If we jump-thread the fallthrough, it's not necessarily the next block.
    if (fallthrough() != state.next_block()) {
      __ Jump(fallthrough()->label());
    }
  } else {
    __ Trap();
  }
}

void HandleNoHeapWritesInterrupt::GenerateCode(MaglevAssembler* masm,
                                               const ProcessingState& state) {
  ZoneLabelRef done(masm);
  Label* deferred = __ MakeDeferredCode(
      [](MaglevAssembler* masm, ZoneLabelRef done, Node* node) {
        ASM_CODE_COMMENT_STRING(masm, "HandleNoHeapWritesInterrupt");
        {
          SaveRegisterStateForCall save_register_state(
              masm, node->register_snapshot());
          __ Move(kContextRegister, masm->native_context().object());
          __ CallRuntime(Runtime::kHandleNoHeapWritesInterrupts, 0);
          save_register_state.DefineSafepointWithLazyDeopt(
              node->lazy_deopt_info());
        }
        __ Jump(*done);
      },
      done, this);

  // The safepoint/interrupt might trigger GC.
  if (v8_flags.verify_write_barriers) {
    __ ResetLastYoungAllocation();
  }

  MaglevAssembler::TemporaryRegisterScope temps(masm);
  Register scratch = temps.AcquireScratch();
  MemOperand check = __ ExternalReferenceAsOperand(
      ExternalReference::address_of_no_heap_write_interrupt_request(
          masm->isolate()),
      scratch);
  __ CompareByteAndJumpIf(check, 0, kNotEqual, scratch, deferred, Label::kFar);
  __ bind(*done);
}

#endif  // V8_ENABLE_MAGLEV

// ---
// Print params
// ---

std::ostream& operator<<(std::ostream& os, CheckType check_type) {
  switch (check_type) {
    case CheckType::kOmitHeapObjectCheck:
      os << "no heapobj check";
      break;
    case CheckType::kCheckHeapObject:
      os << "check heapobj";
      break;
  }
  return os;
}

void SmiConstant::PrintParams(std::ostream& os) const {
  os << "(" << value() << ")";
}

void TaggedIndexConstant::PrintParams(std::ostream& os) const {
  os << "(" << value() << ")";
}

void Int32Constant::PrintParams(std::ostream& os) const {
  os << "(" << value() << ")";
}

void Uint32Constant::PrintParams(std::ostream& os) const {
  os << "(" << value() << ")";
}

void IntPtrConstant::PrintParams(std::ostream& os) const {
  os << "(" << value() << ")";
}

namespace {

void PrintFloat64(std::ostream& os, Float64 value) {
  if (value.is_nan()) {
    os << "(NaN [0x" << std::hex << value.get_bits() << std::dec << "]";
    if (value.is_hole_nan()) {
      os << ", the hole";
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    } else if (value.is_undefined_nan()) {
      os << ", undefined";
#endif
    } else if (value.get_bits() ==
               base::bit_cast<uint64_t>(
                   std::numeric_limits<double>::quiet_NaN())) {
      os << ", quiet NaN";
    }
    os << ")";

  } else {
    os << "(" << value.get_scalar() << ")";
  }
}

}  // namespace

void Float64Constant::PrintParams(std::ostream& os) const {
  PrintFloat64(os, value());
}

void HoleyFloat64Constant::PrintParams(std::ostream& os) const {
  PrintFloat64(os, value());
}

void HeapConstant::PrintParams(std::ostream& os) const {
  os << "(" << *object_.object() << ")";
}

void TrustedConstant::PrintParams(std::ostream& os) const {
  os << "(" << *object_.object() << ")";
}

void DeleteProperty::PrintParams(std::ostream& os) const {
  os << "(" << LanguageMode2String(mode()) << ")";
}

void InitialValue::PrintParams(std::ostream& os) const {
  os << "(" << source().ToString() << ")";
}

void LoadGlobal::PrintParams(std::ostream& os) const {
  os << "(" << *name().object() << ")";
}

void StoreGlobal::PrintParams(std::ostream& os) const {
  os << "(" << *name().object() << ")";
}

void RegisterInput::PrintParams(std::ostream& os) const {
  os << "(" << ValueInput() << ")";
}

void RootConstant::PrintParams(std::ostream& os) const {
  os << "(" << RootsTable::name(index()) << ")";
}

void CreateFunctionContext::PrintParams(std::ostream& os) const {
  os << "(" << *scope_info().object() << ", " << slot_count() << ")";
}

void FastCreateClosure::PrintParams(std::ostream& os) const {
  os << "(" << *shared_function_info().object() << ", "
     << feedback_cell().object() << ")";
}

void CreateClosure::PrintParams(std::ostream& os) const {
  os << "(" << *shared_function_info().object() << ", "
     << feedback_cell().object() << ")";
}

void Allocation::PrintParams(std::ostream& os) const {
  os << "(" << allocation_type() << ", bump=" << bump_size()
     << ", reserved=" << reservation_size();
  if (object()->has_static_map()) {
    os << ", " << *object()->map()->object();
  }
  os << ")";
}

void FoldedAllocation::PrintParams(std::ostream& os) const {
  os << "(" << allocation_type() << ", bump=" << bump_size() << ")";
}

void SubAllocation::PrintParams(std::ostream& os) const {
  os << "(" << allocation_type() << ", offset=" << offset() << ")";
}

void VirtualObject::PrintParams(std::ostream& os) const {
  os << "(";
  if (has_static_map()) {
    os << *map()->object();
  }
  os << ")";
}

void Abort::PrintParams(std::ostream& os) const {
  os << "(" << GetAbortReason(reason()) << ")";
}

void AssertRangeInt32::PrintParams(std::ostream& os) const {
  os << "(" << range_ << ")";
}

void AssertRangeFloat64::PrintParams(std::ostream& os) const {
  os << "(" << range_ << ")";
}

void BuiltinStringPrototypeCharCodeOrCodePointAt::PrintParams(
    std::ostream& os) const {
  switch (mode()) {
    case BuiltinStringPrototypeCharCodeOrCodePointAt::kCharCodeAt:
      os << "(CharCodeAt)";
      break;
    case BuiltinStringPrototypeCharCodeOrCodePointAt::kCodePointAt:
      os << "(CodePointAt)";
      break;
  }
}

void CheckMaps::PrintParams(std::ostream& os) const {
  os << "(";
  bool first = true;
  for (compiler::MapRef map : maps()) {
    if (first) {
      first = false;
    } else {
      os << ", ";
    }
    os << *map.object();
  }
  os << ", " << check_type() << ")";
}

void CheckMapsWithAlreadyLoadedMap::PrintParams(std::ostream& os) const {
  os << "(";
  bool first = true;
  for (compiler::MapRef map : maps()) {
    if (first) {
      first = false;
    } else {
      os << ", ";
    }
    os << *map.object();
  }
  os << ")";
}

void CheckMapsWithMigrationAndDeopt::PrintParams(std::ostream& os) const {
  os << "(";
  bool first = true;
  for (compiler::MapRef map : maps()) {
    if (first) {
      first = false;
    } else {
      os << ", ";
    }
    os << *map.object();
  }
  os << ")";
}

void CheckHomomorphicMap::PrintParams(std::ostream& os) const {
  os << "(" << name_ << ", " << homomorphic_array_ << ", " << check_type()
     << std::hex << ", " << handler_value_ << std::dec << ")";
}

void TransitionElementsKindOrCheckMap::PrintParams(std::ostream& os) const {
  os << "(" << Node::input(0).node() << ", [";
  os << *transition_target().object();
  for (compiler::MapRef source : transition_sources()) {
    os << ", " << *source.object();
  }
  os << "]-->" << *transition_target().object() << ")";
}

void CheckDynamicValue::PrintParams(std::ostream& os) const {
  os << "(" << DeoptimizeReasonToString(deoptimize_reason()) << ")";
}

void CheckValue::PrintParams(std::ostream& os) const {
  os << "(" << *value().object() << ", "
     << DeoptimizeReasonToString(deoptimize_reason()) << ")";
}

void CheckValueEqualsInt32::PrintParams(std::ostream& os) const {
  os << "(" << value() << ", " << DeoptimizeReasonToString(deoptimize_reason())
     << ")";
}

void CheckFloat64SameValue::PrintParams(std::ostream& os) const {
  os << "(" << value().get_scalar() << ", "
     << DeoptimizeReasonToString(deoptimize_reason()) << ")";
}

void CheckValueEqualsString::PrintParams(std::ostream& os) const {
  os << "(" << *value().object() << ", "
     << DeoptimizeReasonToString(deoptimize_reason()) << ")";
}

void CheckInstanceType::PrintParams(std::ostream& os) const {
  os << "(" << first_instance_type_;
  if (first_instance_type_ != last_instance_type_) {
    os << " - " << last_instance_type_;
  }
  os << ", " << check_type() << ")";
}

void CheckMapsWithMigration::PrintParams(std::ostream& os) const {
  os << "(";
  bool first = true;
  for (compiler::MapRef map : maps()) {
    if (first) {
      first = false;
    } else {
      os << ", ";
    }
    os << *map.object();
  }
  os << ")";
}

void CheckMaglevType::PrintParams(std::ostream& os) const {
  os << "(" << expected_type_ << ")";
}

void StoreContextSlotWithWriteBarrier::PrintParams(std::ostream& os) const {
  os << "(" << index_ << ", "
     << (maybe_assigned() == kNotAssigned ? "constant" : "mutable") << ")";
}

void StoreSmiContextCell::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << slot_offset() << std::dec << ", "
     << (maybe_assigned() == kNotAssigned ? "constant" : "mutable") << ")";
}

void StoreInt32ContextCell::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << slot_offset() << std::dec << ", "
     << (maybe_assigned() == kNotAssigned ? "constant" : "mutable") << ")";
}

void StoreFloat64ContextCell::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << slot_offset() << std::dec << ", "
     << (maybe_assigned() == kNotAssigned ? "constant" : "mutable") << ")";
}

void LoadTaggedField::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec;
  if (!property_key().is_none()) {
    os << ": " << property_key();
  }
  if (stable_field_map().has_value()) {
    os << ", field map: " << Brief(*stable_field_map().value().object());
  }
  // TODO(victorgomes): Print compression status only after the result is
  // allocated, since that's when we do decompression marking.
  if (decompresses_tagged_result()) {
    os << ", decompressed";
  } else {
    os << ", compressed";
  }
  if (is_const()) {
    os << ", is_const";
  }
  if (type() != NodeType::kUnknown) {
    os << ", " << type();
  }
  os << ")";
}

void LoadContextSlotNoCells::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ", "
     << (maybe_assigned() == kNotAssigned ? "constant" : "mutable") << ")";
}

void LoadContextSlot::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ", "
     << (maybe_assigned() == kNotAssigned ? "constant" : "mutable") << ")";
}

void LoadFloat64::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ")";
}

void LoadInt32::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ")";
}

void LoadUint32::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ")";
}

void RegExpExecQuickCheckRejects::PrintParams(std::ostream& os) const {
  os << (mode() == Mode::kExec ? "(exec)" : "(match)");
}

void LoadFixedArrayElement::PrintParams(std::ostream& os) const {
  // TODO(victorgomes): Print compression status only after the result is
  // allocated, since that's when we do decompression marking.
  if (decompresses_tagged_result()) {
    os << "(decompressed)";
  } else {
    os << "(compressed)";
  }
  os << ", " << load_type();
}

template <typename Derived, ValueRepresentation value_input_rep>
void StoreFloat64T<Derived, value_input_rep>::PrintParams(
    std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec;
  if constexpr (value_input_rep == ValueRepresentation::kFloat64) {
    switch (static_cast<const Derived*>(this)->mode()) {
      case StoreFloat64Mode::kDefault:
        break;
      case StoreFloat64Mode::kInitializing:
        os << ", initializing";
        break;
      case StoreFloat64Mode::kInitializingSilenced:
        os << ", initializing silenced";
        break;
    }
  }
  os << ")";
}

template class StoreFloat64T<StoreFloat64, ValueRepresentation::kFloat64>;
template class StoreFloat64T<UnsafeStoreHoleyFloat64,
                             ValueRepresentation::kHoleyFloat64>;

template <typename Derived, ValueRepresentation value_input_rep>
void StoreInt32T<Derived, value_input_rep>::PrintParams(
    std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ")";
}

template class StoreInt32T<StoreInt32, ValueRepresentation::kInt32>;
template class StoreInt32T<StoreUint32, ValueRepresentation::kUint32>;

void StoreTaggedFieldNoWriteBarrier::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec;
  if (!property_key().is_none()) {
    os << ": " << property_key();
  }
  os << ", " << (maybe_assigned() == kNotAssigned ? "constant" : "mutable")
     << ")";
}

std::ostream& operator<<(std::ostream& os, StoreMap::Kind kind) {
  switch (kind) {
    case StoreMap::Kind::kInitializing:
      os << "Initializing";
      break;
    case StoreMap::Kind::kInlinedAllocation:
      os << "InlinedAllocation";
      break;
    case StoreMap::Kind::kTransitioning:
      os << "Transitioning";
      break;
  }
  return os;
}

void StoreMap::PrintParams(std::ostream& os) const {
  os << "(" << *map_.object() << ", " << kind() << ")";
}

void StoreTaggedFieldWithWriteBarrier::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec;
  if (!property_key().is_none()) {
    os << ": " << property_key();
  }
  os << ", " << (maybe_assigned() == kNotAssigned ? "constant" : "mutable")
     << ", maybe_smi:" << value_can_be_smi();
  os << ")";
}

void StoreTrustedPointerFieldWithWriteBarrier::PrintParams(
    std::ostream& os) const {
  os << "(0x" << std::hex << offset() << std::dec << ")";
}

void LoadNamedGeneric::PrintParams(std::ostream& os) const {
  os << "(" << *name_.object() << ")";
}

void LoadNamedFromSuperGeneric::PrintParams(std::ostream& os) const {
  os << "(" << *name_.object() << ")";
}

void LoadDictionaryField::PrintParams(std::ostream& os) const {
  os << " " << name().object();
  os << " index=" << dictionary_index();
}

void SetNamedGeneric::PrintParams(std::ostream& os) const {
  os << "(" << *name_.object() << ")";
}

void DefineNamedOwnGeneric::PrintParams(std::ostream& os) const {
  os << "(" << *name_.object() << ", in_literal:" << in_literal() << ")";
}

void GapMove::PrintParams(std::ostream& os) const {
  os << "(" << source() << " → " << target() << ")";
}

void ConstantGapMove::PrintParams(std::ostream& os) const {
  os << "(";
  GetCurrentGraphLabeller()->PrintNodeLabel(os, node_, false);
  os << " → " << target() << ")";
}

void Float64IsNan::PrintParams(std::ostream& os) const {
  if (flip()) {
    os << "(flipped)";
  }
}

void Float64ToBoolean::PrintParams(std::ostream& os) const {
  if (flip()) {
    os << "(flipped)";
  }
}

void Int32ToBoolean::PrintParams(std::ostream& os) const {
  if (flip()) {
    os << "(flipped)";
  }
}

void IntPtrToBoolean::PrintParams(std::ostream& os) const {
  if (flip()) {
    os << "(flipped)";
  }
}

void Float64Ieee754Unary::PrintParams(std::ostream& os) const {
  switch (ieee_function_) {
#define CASE(MathName, ExtName, EnumName) \
  case Ieee754Function::k##EnumName:      \
    os << "(" << #EnumName << ")";        \
    break;
    IEEE_754_UNARY_LIST(CASE)
#undef CASE
  }
}

void Float64Ieee754Binary::PrintParams(std::ostream& os) const {
  switch (ieee_function_) {
#define CASE(MathName, ExtName, EnumName) \
  case Ieee754Function::k##EnumName:      \
    os << "(" << #EnumName << ")";        \
    break;
    IEEE_754_BINARY_LIST(CASE)
#undef CASE
  }
}

void Float64Sqrt::PrintParams(std::ostream& os) const { os << "(MathSqrt)"; }

void Float64Round::PrintParams(std::ostream& os) const {
  switch (kind_) {
    case Kind::kCeil:
      os << "(ceil)";
      return;
    case Kind::kFloor:
      os << "(floor)";
      return;
    case Kind::kNearest:
      os << "(nearest)";
      return;
    case Kind::kTrunc:
      os << "(trunc)";
      return;
  }
}

void Phi::PrintParams(std::ostream& os) const {
  os << "(" << (owner().is_valid() ? owner().ToString() : "VO") << ")";
}

void Call::PrintParams(std::ostream& os) const {
  os << "(" << receiver_mode_ << ", ";
  switch (target_type_) {
    case TargetType::kJSFunction:
      os << "JSFunction";
      break;
    case TargetType::kAny:
      os << "Any";
      break;
  }
  os << ")";
}

void CallSelf::PrintParams(std::ostream& os) const {}

void CallKnownJSFunction::PrintParams(std::ostream& os) const {
  os << "(" << shared_function_info_.object() << ", " << use_repr_hints_ << ")";
}

void CallKnownBuiltin::PrintParams(std::ostream& os) const {
  os << "(" << Builtins::name(builtin_id_) << ")";
}

void CallKnownApiFunction::PrintParams(std::ostream& os) const {
  os << "(";
  switch (mode()) {
    case kNoProfiling:
      os << "no profiling, ";
      break;
    case kNoProfilingInlined:
      os << "no profiling inlined, ";
      break;
    case kGeneric:
      break;
  }
  os << function_template_info_.object() << ")";
}

void CallBuiltin::PrintParams(std::ostream& os) const {
  os << "(" << Builtins::name(builtin()) << ")";
}

void CallForwardVarargs::PrintParams(std::ostream& os) const {
  if (start_index() == 0) return;
  os << "(" << start_index() << ")";
}

void ConstructForwardVarargs::PrintParams(std::ostream& os) const {
  if (start_index() == 0) return;
  os << "(" << start_index() << ")";
}

void CallRuntime::PrintParams(std::ostream& os) const {
  os << "(" << Runtime::FunctionForId(function_id())->name() << ")";
}

int ReduceInterruptBudgetForLoop::MaxCallStackArgs() const { return 3; }

void ReduceInterruptBudgetForLoop::PrintParams(std::ostream& os) const {
  os << "(" << amount() << ", " << osr_offset().ToInt() << ")";
}

void ReduceInterruptBudgetForEntry::PrintParams(std::ostream& os) const {
  os << "(" << amount() << ")";
}

void Deopt::PrintParams(std::ostream& os) const {
  os << "(" << DeoptimizeReasonToString(deoptimize_reason()) << ")";
}

void Throw::PrintParams(std::ostream& os) const {
  os << "(" << Runtime::FunctionForId(runtime_function())->name() << ", "
     << "has_input=" << has_input() << ")";
}

void BranchIfRootConstant::PrintParams(std::ostream& os) const {
  os << "(" << RootsTable::name(root_index()) << ")";
}

void BranchIfTypeOf::PrintParams(std::ostream& os) const {
  os << "(" << literal() << ")";
}

void BranchIfFloat64Compare::PrintParams(std::ostream& os) const {
  os << "(" << operation_ << ")";
}

void BranchIfInt32Compare::PrintParams(std::ostream& os) const {
  os << "(" << operation_ << ")";
}

void BranchIfInt32BitwiseAndNonZero::PrintParams(std::ostream& os) const {
  os << "(0x" << std::hex << static_cast<uint32_t>(mask_) << std::dec << ")";
}

void BranchIfUint32Compare::PrintParams(std::ostream& os) const {
  os << "(" << operation_ << ")";
}

void ExtendPropertiesBackingStore::PrintParams(std::ostream& os) const {
  os << "(" << old_length_ << ")";
}

void AllocateElementsArray::PrintParams(std::ostream& os) const {
  os << "(" << elements_kind_ << ", " << allocation_type() << ")";
}

void CreateFastArrayElements::PrintParams(std::ostream& os) const {
  os << "(" << allocation_type() << ")";
}

std::optional<int32_t> NodeBase::TryGetInt32ConstantInput(int index) const {
  const ValueNode* node = input_node(index);
  if (auto smi = node->TryCast<SmiConstant>()) {
    return smi->value().value();
  }
  if (auto i32 = node->TryCast<Int32Constant>()) {
    return i32->value();
  }
  return {};
}

VirtualObject::VirtualObject(uint64_t bitfield, uint32_t id, Zone* zone,
                             const vobj::ObjectLayout* object_layout,
                             compiler::OptionalMapRef map, uint32_t slot_count)
    : VirtualObject(bitfield, map, id, object_layout, slot_count,
                    zone->AllocateArray<ValueNode*>(slot_count)) {
  DCHECK_NOT_NULL(object_layout);
  int header_slot_count = object_layout->header_fields.length();
  int body_slot_count = slot_count - header_slot_count;
  SBXCHECK_GE(body_slot_count, 0);

#ifdef DEBUG
  // Sanity-check the requested object layout here.
  auto l = object_layout;
  // If it has "body" fields,
  // i.e. any non-header fields, then they must be specified in object_layout
  // and their size must be a multiple of the body field size.
  if (body_slot_count > 0) {
    DCHECK_NE(l->body_field_type, vobj::FieldType::kNone);
  }
  if (map.has_value()) {
    if (body_slot_count > 0) {
      DCHECK_EQ(map->instance_size() % FieldSizeOf(l->body_field_type), 0);
    }
    if (map->instance_size() != 0) {
      DCHECK_GE(map->instance_size(), l->header_size);
    }
  }
#endif  // DEBUG

  // Initialize to nullptr; we check against this in BuildInlinedAllocation to
  // verify that all slots have been initialized by the caller.
  static_assert(kUninitializedSlotValue == nullptr);
  memset(slots_.data(), 0, slot_count * sizeof(slots_[0]));
}
compiler::MapRef VirtualObject::map_from_slot(
    compiler::JSHeapBroker* broker) const {
  ValueNode* value = get(offsetof(HeapObject, map_));
  return MakeRef(broker, i::Cast<Map>(*value->Reify(broker->local_isolate())));
}

compiler::OptionalMapRef VirtualObject::TryGetMapFromSlot(
    compiler::JSHeapBroker* broker) const {
  compiler::OptionalHeapObjectRef maybe_constant =
      get(offsetof(HeapObject, map_))->TryGetConstant(broker);
  if (!maybe_constant.has_value()) return {};
  return maybe_constant->AsMap();
}
#undef __

}  // namespace maglev
}  // namespace internal
}  // namespace v8
