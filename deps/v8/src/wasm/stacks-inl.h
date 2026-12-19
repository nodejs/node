// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_STACKS_INL_H_
#define V8_WASM_STACKS_INL_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include "src/wasm/stacks.h"
// Include the non-inl header before the rest of the headers.

#include "src/common/assert-scope.h"
#include "src/execution/isolate.h"
#include "src/execution/stack-guard.h"
#include "src/sandbox/check.h"

namespace v8::internal::wasm {

namespace detail {

V8_INLINE void SaveOutgoingJumpBuffer(Isolate* isolate, StackMemory* from,
                                      Address sp, Address fp, Address pc,
                                      bool is_on_central_stack) {
  from->jmpbuf()->sp = sp;
  from->jmpbuf()->fp = fp;
  from->jmpbuf()->pc = pc;
  from->jmpbuf()->stack_limit =
      reinterpret_cast<void*>(isolate->stack_guard()->real_jslimit());
  from->jmpbuf()->is_on_central_stack = is_on_central_stack;
  from->set_contains_only_old_pointers(false);
}

V8_INLINE void AttachStackChainToParent(StackMemory* to, StackMemory* parent) {
  // To resume multiple stacks at once, update the parent of the tail of the
  // list.
  StackMemory* tail = to;
  while (tail->jmpbuf()->parent != nullptr) {
    tail = tail->jmpbuf()->parent;
  }
  tail->jmpbuf()->parent = parent;
}

V8_INLINE void UpdateStackLimitForSwitch(Isolate* isolate, StackMemory* to) {
  uintptr_t limit = reinterpret_cast<uintptr_t>(to->jmpbuf()->stack_limit);
  // Synchronize the stack limit with the active continuation for
  // stack-switching. This can be done before or after changing the stack
  // pointer itself, as long as we update both before the next stack check.
  // {StackGuard::SetStackLimitForStackSwitching} doesn't update the value of
  // the jslimit if it contains a sentinel value, and it is also thread-safe. So
  // if an interrupt is requested before, during or after this call, it will be
  // preserved and handled at the next stack check.
  isolate->stack_guard()->SetStackLimitForStackSwitching(limit);
}

}  // namespace detail

// Centralizes all the shared logic for switching stacks: saving the register
// state, updating the active stack, the stack pointer, the stack limit, the
// central stack info, ...
// {handler_child} is optional and only valid for suspend: if non-null, it must
// be the direct child of {to} ({handler_child->jmpbuf()->parent == to})
// already located by the caller, avoiding a second parent-chain walk.
template <JumpBuffer::StackState new_state_of_old_stack,
          JumpBuffer::StackState expected_target_state>
V8_INLINE void SwitchStacks(Isolate* isolate, StackMemory* from,
                            StackMemory* to, Address sp, Address fp, Address pc,
                            StackMemory* handler_child = nullptr) {
  constexpr bool is_resume = expected_target_state == JumpBuffer::Suspended;
  if constexpr (is_resume) {
    static_assert(new_state_of_old_stack == JumpBuffer::Inactive);
  } else {
    static_assert(expected_target_state == JumpBuffer::Inactive);
    static_assert(new_state_of_old_stack == JumpBuffer::Suspended ||
                  new_state_of_old_stack == JumpBuffer::Retired);
  }

  SBXCHECK_EQ(from->jmpbuf()->state, JumpBuffer::Active);
  DCHECK_EQ(from, isolate->isolate_data()->active_stack());
  DCHECK_NULL(from->effect_handlers());

  from->jmpbuf()->state = new_state_of_old_stack;
  if constexpr (new_state_of_old_stack == JumpBuffer::Inactive) {
    detail::SaveOutgoingJumpBuffer(
        isolate, from, sp, fp, pc,
        isolate->thread_local_top()->is_on_central_stack_flag_);
  } else if constexpr (new_state_of_old_stack == JumpBuffer::Suspended) {
    DCHECK(!isolate->thread_local_top()->is_on_central_stack_flag_);
    detail::SaveOutgoingJumpBuffer(isolate, from, sp, fp, pc, false);
  }
  SBXCHECK_EQ(to->jmpbuf()->state, expected_target_state);
  to->jmpbuf()->state = JumpBuffer::Active;
  if constexpr (is_resume) {
    DCHECK_NULL(to->effect_handlers());
  } else {
    // {to} is leaving the Inactive resume state (return, suspend-to, or
    // cross-stack exception unwind), so its effect handler slice no longer
    // applies.
    to->set_effect_handlers(nullptr);
  }
  isolate->isolate_data()->set_active_stack(to);
  DisallowGarbageCollection no_gc;
  if constexpr (is_resume) {
    DCHECK_NULL(handler_child);
    detail::AttachStackChainToParent(to, from);
  } else if constexpr (new_state_of_old_stack == JumpBuffer::Retired) {
    // Return or exception unwind always steps directly to {from}'s parent.
    DCHECK_NULL(handler_child);
    DCHECK_EQ(from->jmpbuf()->parent, to);
    from->jmpbuf()->parent = nullptr;
  } else {
    // Suspend.
    StackMemory* prev = handler_child;
    if (prev == nullptr) {
      prev = from;
      StackMemory* skipped = from->jmpbuf()->parent;
      while (skipped != to) {
        // Should have been checked already.
        DCHECK(!skipped->jmpbuf()->is_on_central_stack);
        prev = skipped;
        skipped = skipped->jmpbuf()->parent;
      }
    } else {
      DCHECK_EQ(prev->jmpbuf()->parent, to);
    }
    // Clear the parent to mark the end of the suspended stack chain.
    prev->jmpbuf()->parent = nullptr;
  }
  detail::UpdateStackLimitForSwitch(isolate, to);

  // Update the central stack info.
  if constexpr (is_resume) {
    DCHECK(!to->jmpbuf()->is_on_central_stack);
    if (isolate->thread_local_top()->is_on_central_stack_flag_) {
      isolate->thread_local_top()->is_on_central_stack_flag_ = false;
      // Record the current central stack SP, we will switch back to it for
      // non-wasm calls. Save the previous value to restore it when we return to
      // this stack.
      from->set_central_stack_sp(
          isolate->thread_local_top()->central_stack_sp_);
      isolate->thread_local_top()->central_stack_sp_ = from->jmpbuf()->sp;
      isolate->thread_local_top()->central_stack_limit_ =
          reinterpret_cast<Address>(from->jmpbuf()->stack_limit);
    }
  } else {
    if (to->jmpbuf()->is_on_central_stack) {
      isolate->thread_local_top()->is_on_central_stack_flag_ = true;
      isolate->thread_local_top()->central_stack_sp_ = to->central_stack_sp();
#if DEBUG
      from->set_central_stack_sp(kNullAddress);
#endif
      isolate->thread_local_top()->central_stack_limit_ =
          reinterpret_cast<Address>(to->jmpbuf()->stack_limit);
    } else if constexpr (new_state_of_old_stack == JumpBuffer::Retired) {
      if (isolate->thread_local_top()->is_on_central_stack_flag_) {
        isolate->thread_local_top()->is_on_central_stack_flag_ = false;
      }
    } else {
      DCHECK(!isolate->thread_local_top()->is_on_central_stack_flag_);
    }
  }
}

// Fused stack switch for WasmFX `switch`: suspends {from} (Active, off the
// central stack), detaches the chain ending at {handler_child} from Inactive
// handler {parent} ({handler_child->jmpbuf()->parent == parent}), and activates
// Suspended off-central-stack target {to} as {parent}'s new child.
//
// Intentional differences from SuspendStack(from -> parent) +
// ResumeStack(parent -> to):
// - {parent} stays Inactive and its frames are untouched, so its
//   {contains_only_old_pointers_} flag remains valid and does not need to be
//   dirtied.
// - {ThreadLocalTop::central_stack_sp_} and {central_stack_limit_} need no
//   update even when {parent} is on the central stack:
//   {find_wasmfx_handler_stack} never walks past an {is_on_central_stack}
//   stack, so {ThreadLocalTop} already holds {parent}'s saved central-stack
//   bounds (and {parent->jmpbuf()} is unmodified by switch).
// - All state checks execute before any mutation (rejecting {to == from}).
V8_INLINE void SwitchStacksForWasmFXSwitch(Isolate* isolate, StackMemory* from,
                                           StackMemory* parent,
                                           StackMemory* handler_child,
                                           StackMemory* to, Address sp,
                                           Address fp, Address pc) {
  SBXCHECK_EQ(from->jmpbuf()->state, JumpBuffer::Active);
  DCHECK_EQ(from, isolate->isolate_data()->active_stack());
  DCHECK_NULL(from->effect_handlers());
  DCHECK(!isolate->thread_local_top()->is_on_central_stack_flag_);
  DCHECK_EQ(parent->jmpbuf()->state, JumpBuffer::Inactive);
  SBXCHECK_EQ(to->jmpbuf()->state, JumpBuffer::Suspended);
  DCHECK_NULL(to->effect_handlers());
  DCHECK(!to->jmpbuf()->is_on_central_stack);
  DCHECK_NOT_NULL(handler_child);
  DCHECK_EQ(handler_child->jmpbuf()->parent, parent);
  DCHECK_IMPLIES(handler_child != from,
                 !handler_child->jmpbuf()->is_on_central_stack);
  DCHECK_IMPLIES(
      parent->jmpbuf()->is_on_central_stack,
      isolate->thread_local_top()->central_stack_sp_ == parent->jmpbuf()->sp);
  DCHECK_IMPLIES(parent->jmpbuf()->is_on_central_stack,
                 isolate->thread_local_top()->central_stack_limit_ ==
                     reinterpret_cast<Address>(parent->jmpbuf()->stack_limit));

  from->jmpbuf()->state = JumpBuffer::Suspended;
  detail::SaveOutgoingJumpBuffer(isolate, from, sp, fp, pc, false);

  handler_child->jmpbuf()->parent = nullptr;

  to->jmpbuf()->state = JumpBuffer::Active;
  isolate->isolate_data()->set_active_stack(to);
  DisallowGarbageCollection no_gc;
  detail::AttachStackChainToParent(to, parent);

  detail::UpdateStackLimitForSwitch(isolate, to);
}

}  // namespace v8::internal::wasm

#endif  // V8_WASM_STACKS_INL_H_
