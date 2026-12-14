// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_IR_INL_H_
#define V8_MAGLEV_MAGLEV_IR_INL_H_

#include "src/maglev/maglev-ir.h"
// Include the non-inl header before the rest of the headers.

#include "src/base/bits.h"
#include "src/interpreter/bytecode-register.h"
#include "src/maglev/maglev-deopt-frame-visitor.h"
#include "src/sandbox/js-dispatch-table-inl.h"

namespace v8 {
namespace internal {
namespace maglev {

#ifdef DEBUG
inline RegList GetGeneralRegistersUsedAsInputs(
    const EagerDeoptInfo* deopt_info) {
  RegList regs;
  InputLocation* input = deopt_info->input_locations();
  deopt_info->ForEachInput([&regs, &input](ValueNode* value) {
    if (input->IsGeneralRegister()) {
      regs.set(input->AssignedGeneralRegister());
    }
    input++;
  });
  return regs;
}
#endif  // DEBUG

// Helper macro for checking that a reglist is empty which prints the contents
// when non-empty.
#define DCHECK_REGLIST_EMPTY(...) DCHECK_EQ((__VA_ARGS__), RegList{})

// ---
// Int32 multiplication helpers.
// ---

inline bool IsInt32MultiplyByOne(int32_t constant) { return constant == 1; }

inline std::optional<int> TryGetInt32MultiplyPowerOfTwoShift(int32_t constant) {
  if (constant > 1 &&
      base::bits::IsPowerOfTwo(static_cast<uint32_t>(constant))) {
    return base::bits::WhichPowerOfTwo(static_cast<uint32_t>(constant));
  }
  return {};
}

inline std::optional<int> TryGetInt32MultiplyPlusOneShift(int32_t constant) {
  return constant >= 3 ? TryGetInt32MultiplyPowerOfTwoShift(constant - 1)
                       : std::nullopt;
}

// ---
// Value location constraint setting helpers.
// ---

static constexpr int kNoVreg = -1;

inline void DefineAsRegister(Node* node) {
  node->result().SetUnallocated(
      compiler::UnallocatedOperand::MUST_HAVE_REGISTER, kNoVreg);
}
inline void DefineAsConstant(Node* node) {
  node->result().SetUnallocated(compiler::UnallocatedOperand::NONE, kNoVreg);
}

inline void DefineAsFixed(Node* node, Register reg) {
  node->result().SetUnallocated(compiler::UnallocatedOperand::FIXED_REGISTER,
                                reg.code(), kNoVreg);
}

// TODO(v8:7700): Create generic DefineSameAs(..., int input).
inline void DefineSameAsFirst(Node* node) {
  node->result().SetUnallocated(kNoVreg, 0);
}

inline void UseRegister(Input input) {
  input.location()->SetUnallocated(
      compiler::UnallocatedOperand::MUST_HAVE_REGISTER,
      compiler::UnallocatedOperand::USED_AT_END, kNoVreg);
}
inline void UseAndClobberRegister(Input input) {
  input.location()->SetUnallocated(
      compiler::UnallocatedOperand::MUST_HAVE_REGISTER,
      compiler::UnallocatedOperand::USED_AT_START, kNoVreg);
}
inline void UseAny(Input input) {
  input.location()->SetUnallocated(
      compiler::UnallocatedOperand::REGISTER_OR_SLOT_OR_CONSTANT,
      compiler::UnallocatedOperand::USED_AT_END, kNoVreg);
}
inline void UseFixed(Input input, Register reg) {
  input.location()->SetUnallocated(compiler::UnallocatedOperand::FIXED_REGISTER,
                                   reg.code(), kNoVreg);
  input.node()->SetHint(input.operand());
}
inline void UseFixed(Input input, DoubleRegister reg) {
  input.location()->SetUnallocated(
      compiler::UnallocatedOperand::FIXED_FP_REGISTER, reg.code(), kNoVreg);
  input.node()->SetHint(input.operand());
}
inline void UseAndClobberFixed(Input input, Register reg) {
  input.location()->SetUnallocated(
      compiler::UnallocatedOperand::FIXED_REGISTER, reg.code(),
      compiler::UnallocatedOperand::USED_AT_START, kNoVreg);
  input.node()->SetHint(input.operand());
}

CallKnownJSFunction::CallKnownJSFunction(
    uint64_t bitfield, JSDispatchHandle dispatch_handle,
    compiler::SharedFunctionInfoRef shared_function_info, ValueNode* closure,
    ValueNode* context, ValueNode* receiver, ValueNode* new_target,
    const compiler::FeedbackSource& feedback_source,
    bool can_inline_js_to_wasm_wrapper)
    : Base(CanInlineJSToWasmWrapperField::update(
          bitfield, can_inline_js_to_wasm_wrapper)),
      builtin_id_(shared_function_info.HasBuiltinId()
                      ? shared_function_info.builtin_id()
                      : Builtin::kNoBuiltinId),
      dispatch_handle_(dispatch_handle),
      shared_function_info_(shared_function_info),
      expected_parameter_count_(
          Isolate::Current()->js_dispatch_table().GetParameterCount(
              dispatch_handle)),
      feedback_source_(feedback_source) {
  set_input(kTargetIndex, closure);
  set_input(kContextIndex, context);
  set_input(kReceiverIndex, receiver);
  set_input(kNewTargetIndex, new_target);
}

CallKnownBuiltin::CallKnownBuiltin(
    uint64_t bitfield, Builtin builtin_id, JSDispatchHandle dispatch_handle,
    compiler::SharedFunctionInfoRef shared_function_info, ValueNode* closure,
    ValueNode* context, ValueNode* receiver, ValueNode* new_target,
    const compiler::FeedbackSource& feedback_source)
    : Base(bitfield),
      builtin_id_(builtin_id),
      shared_function_info_(shared_function_info),
      expected_parameter_count_(
          Isolate::Current()->js_dispatch_table().GetParameterCount(
              dispatch_handle)),
      feedback_source_(feedback_source) {
  set_input(kTargetIndex, closure);
  set_input(kContextIndex, context);
  set_input(kReceiverIndex, receiver);
  set_input(kNewTargetIndex, new_target);
}

void NodeBase::ClearInputs() {
  for (Input input : inputs()) {
    input.clear();
  }
}

void NodeBase::OverwriteWith(Opcode new_opcode,
                             std::optional<OpProperties> maybe_new_properties) {
  OpProperties new_properties = maybe_new_properties.has_value()
                                    ? maybe_new_properties.value()
                                    : StaticPropertiesForOpcode(new_opcode);
#ifdef DEBUG
  CheckCanOverwriteWith(new_opcode, new_properties);
#endif
  set_opcode(new_opcode);
  set_properties(new_properties);
  int new_input_count = StaticInputCountForOpcode(new_opcode);
  if (input_count() != new_input_count) {
    bitfield_ = InputCountField::update(bitfield_, new_input_count);
  }
}

template <typename NodeT, typename... Args>
NodeT* NodeBase::OverwriteWith(Args&&... args) {
#ifdef DEBUG
  CheckCanOverwriteWith(opcode_of<NodeT>, NodeT::kProperties);
  DCHECK(state_ == kNull || state_ == kOwner);
  State saved_state = state_;
#endif
  // Placement-new re-initializes base subobjects; preserve owner/state and
  // (for ValueNodes) existing use_count_ so downstream users stay tracked.
  // ValueNode bitfield flags (can_truncate_to_int32,
  // decompresses_tagged_result) are intentionally reset: false is conservative
  // for truncation, and decompression marking only runs after regalloc info
  // allocation (disallowed by the state_ DCHECK above).
  BasicBlock* saved_owner = owner_;
  int old_input_count = input_count();
  [[maybe_unused]] int saved_use_count = 0;
  if constexpr (std::is_base_of_v<ValueNode, NodeT>) {
    saved_use_count = Cast<ValueNode>()->use_count_;
  }
  // If overwriting reclaimed prefix metadata bytes (e.g., RegisterSnapshot)
  // for additional input slots, zero the newly added slots so set_input() sees
  // null.
  for (int i = old_input_count; i < static_cast<int>(NodeT::kInputCount); ++i) {
    *(input_base() - i) = nullptr;
  }
  uint64_t bitfield = OpcodeField::encode(opcode_of<NodeT>) |
                      OpPropertiesField::encode(NodeT::kProperties) |
                      InputCountField::encode(NodeT::kInputCount);
  NodeT* new_node = new (this) NodeT(bitfield, std::forward<Args>(args)...);
  static_cast<NodeBase*>(new_node)->owner_ = saved_owner;
#ifdef DEBUG
  static_cast<NodeBase*>(new_node)->state_ = saved_state;
#endif
  if constexpr (std::is_base_of_v<ValueNode, NodeT>) {
    static_cast<ValueNode*>(new_node)->use_count_ = saved_use_count;
  }
  return new_node;
}

void NodeBase::OverwriteWithIdentityTo(ValueNode* node) {
  // Identity is pure and has 1 input (slot 0 is closest to input_base()), so
  // overwriting only requires at least 1 existing input and no prefix
  // preservation.
  DCHECK_GE(input_count(), 1);
  // Remove use of all inputs first.
  ClearInputs();
  set_opcode(Opcode::kIdentity);
  set_properties(StaticPropertiesForOpcode(Opcode::kIdentity));
  bitfield_ = InputCountField::update(bitfield_, 1);
  set_input(0, node);
}

void NodeBase::OverwriteWithReturnValue(ValueNode* node) {
  DCHECK_EQ(opcode(), Opcode::kCallKnownJSFunction);
  // This node might eventually be overwritten by conversion nodes which need
  // a register snapshot.
  DCHECK(properties().needs_register_snapshot());
  if (node->is_tagged()) {
    return OverwriteWithIdentityTo(node);
  }

  DCHECK_GE(input_count(), 1);
  // Remove use of all inputs first.
  ClearInputs();
  RegisterSnapshot registers = register_snapshot();
  set_opcode(Opcode::kReturnedValue);
  set_properties(StaticPropertiesForOpcode(Opcode::kReturnedValue));
  bitfield_ = InputCountField::update(bitfield_, 1);
  // After updating the input count, the possition of the register snapshot is
  // wrong. We simply write a copy to the new location.
  set_register_snapshot(registers);
  set_input(0, node);
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_IR_INL_H_
