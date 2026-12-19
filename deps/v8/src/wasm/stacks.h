// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_STACKS_H_
#define V8_WASM_STACKS_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <optional>

#include "src/base/functional/function-ref.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/objects/visitors.h"
#include "src/sandbox/external-pointer-table.h"
#include "src/utils/allocation.h"
#include "src/wasm/value-type.h"

namespace v8 {
class Isolate;
namespace internal {
class ThreadLocalTop;
}
}

namespace v8::internal::wasm {

class StackMemory;
struct EffectHandlerEntry;

struct JumpBuffer {
  Address sp;
  Address fp;
  Address pc;
  void* stack_limit;
  StackMemory* parent = nullptr;
  bool is_on_central_stack;

  // We track the state below to prevent stack corruptions under the sandbox
  // security model.
  // Assuming that the external pointer to the jump buffer has been corrupted
  // and replaced with a different jump buffer, we check its state before
  // resuming it to verify that it is not Active or Retired.
  // The distinction between Suspended and Inactive may not be strictly
  // necessary since we currently always pass a single JS value in the return
  // register across stacks (either the Promise, the result of the Promise, or
  // the result of the export). However adding a state does not cost anything
  // and is more robust against potential changes in the calling conventions.
  enum StackState : int32_t {
    Active,     // The (unique) active stack. The jump buffer is invalid in that
                // state.
    Suspended,  // A stack suspended by WasmSuspend.
    Inactive,   // A parent/ancestor of the active stack. In other words, a
                // stack that either called or resumed a suspendable stack.
    Retired     // A finished stack. The jump buffer is invalid in that state.
  };
  StackState state;
};

class V8_EXPORT_PRIVATE StackMemory
#ifdef V8_COMPRESS_POINTERS
    : public ExternalPointerTable::ManagedResource {
#else
    : public Malloced {
#endif  // V8_COMPRESS_POINTERS
 public:
  static std::unique_ptr<StackMemory> New() {
    return std::unique_ptr<StackMemory>(new StackMemory());
  }

  // Returns a non-owning view of the central stack. This may be
  // the simulator's stack when running on the simulator.
  static StackMemory* GetCentralStackView(Isolate* isolate);

  StackMemory(const StackMemory&) = delete;
  StackMemory& operator=(const StackMemory&) = delete;
  ~StackMemory();
  V8_INLINE Address limit() const {
    return reinterpret_cast<Address>(active_segment_ ? active_segment_->limit_
                                                     : limit_);
  }
  void* jslimit() const;
  void UpdateCentralStackLimit(Isolate* isolate);
#ifdef USE_SIMULATOR
  // To perform runtime calls with different signatures, some simulators
  // prepare a fixed number of arguments which is an upper bound of the actual
  // parameter count. The extra stack slots contain arbitrary data and are
  // never used, but with stack-switching this can happen close to the stack
  // start, so we need to reserve a safety gap to ensure that the addresses
  // are at least mapped to prevent a crash.
  static constexpr int kStackBaseSafetyOffset = 20 * kSystemPointerSize;
#else
  static constexpr int kStackBaseSafetyOffset = 0;
#endif

  V8_INLINE Address base() const {
    Address memory_limit = active_segment_
                               ? active_segment_->base()
                               : reinterpret_cast<Address>(limit_ + size_);
    return memory_limit - kStackBaseSafetyOffset;
  }
  void set_current_continuation(Tagged<WasmContinuationObject> cont) {
    current_cont_ = cont;
    contains_only_old_pointers_ = false;
  }
  void set_stack_obj(Tagged<WasmStackObject> stack) {
    stack_obj_ = stack;
    contains_only_old_pointers_ = false;
  }
  Tagged<WasmStackObject> stack_obj() { return stack_obj_; }
  V8_INLINE JumpBuffer* jmpbuf() { return &jmpbuf_; }
  V8_INLINE bool Contains(Address addr) const {
    if (!owned_) {
      return reinterpret_cast<Address>(limit_) <= addr && addr <= base();
    }
    for (auto segment = first_segment_; segment;
         segment = segment->next_segment_) {
      if (reinterpret_cast<Address>(segment->limit_) <= addr &&
          addr <= segment->base()) {
        return true;
      }
      if (segment == active_segment_) break;
    }
    return false;
  }
  int id() { return id_; }
  bool IsActive() { return jmpbuf_.state == JumpBuffer::Active; }
  bool IsCentral() const { return !owned_; }
  void set_index(size_t index) { index_ = index; }
  size_t index() { return index_; }
  size_t allocated_size() {
    size_t size = 0;
    auto segment = first_segment_;
    while (segment) {
      size += segment->size_;
      segment = segment->next_segment_;
    }
    return size;
  }
  void FillWith(uint8_t value) {
    auto segment = first_segment_;
    while (segment) {
      memset(segment->limit_, value, segment->size_);
      segment = segment->next_segment_;
    }
  }
  void Iterate(v8::internal::RootVisitor* v, Isolate* isolate,
               ThreadLocalTop* thread);

  // We record the fp of the segment's parent frame (relocated to just below the
  // return slots) to facilitate shrinking the current segment on return.
  Address parent_frame_fp() const { return active_segment_->parent_frame_fp; }
  Address GetParentSegmentOldFP(Address child_fp) const;
  bool Grow(Address parent_frame_fp, size_t min_size);
  Address Shrink();
  void ShrinkTo(Address stack_address);

  // Manage OS thread stack bounds (e.g. Windows TEB StackBase/StackLimit)
  // across central and secondary stack switches.
#if V8_OS_WIN && !defined(USE_SIMULATOR)
  void SwitchStackBoundsFromCentral();
  void SetCurrentThreadStackBounds();
  static void RestoreCentralStackBounds();
#else
  void SwitchStackBoundsFromCentral() { DCHECK(owned_); }
  void SetCurrentThreadStackBounds() { DCHECK(owned_); }
  static void RestoreCentralStackBounds() {}
#endif
  bool contains_only_old_pointers() const {
    return contains_only_old_pointers_;
  }
  void set_contains_only_old_pointers(bool value) {
    contains_only_old_pointers_ = value;
  }

  void Reset();

  class StackSegment {
   public:
    Address base() const { return reinterpret_cast<Address>(limit_ + size_); }
    size_t size() const { return size_; }

   private:
    explicit StackSegment(size_t size);
    ~StackSegment();
    uint8_t* limit_;
    size_t size_;

    // References to segments of segmented stack
    StackSegment* next_segment_ = nullptr;
    StackSegment* prev_segment_ = nullptr;
    Address parent_frame_fp = 0;

    friend class StackMemory;
  };

  struct StackSwitchInfo {
    // Source FP and target SP of the frame that switched to the central stack.
    // The source FP is in the secondary stack, the target SP is in the central
    // stack.
    // The stack cannot be suspended while it is on the central stack, so there
    // can be at most one switch for a given stack.
    Address source_fp = kNullAddress;
    Address target_sp = kNullAddress;
    bool has_value() const { return source_fp != kNullAddress; }
  };
  const StackSwitchInfo& stack_switch_info() const {
    return stack_switch_info_;
  }
  void set_stack_switch_info(Address fp, Address sp) {
    stack_switch_info_ = {fp, sp};
  }
  void clear_stack_switch_info() {
    stack_switch_info_.source_fp = kNullAddress;
  }

  void set_func_ref(Tagged<WasmFuncRef> func_ref) {
    func_ref_ = func_ref;
    contains_only_old_pointers_ = false;
  }
  Tagged<WasmFuncRef> func_ref() const { return func_ref_; }
  static int func_ref_offset() { return OFFSET_OF(StackMemory, func_ref_); }

  static int JSGrowableStackLimitMarginKB() {
    if (!v8_flags.wasm_growable_stacks) {
      return V8_STACK_LIMIT_MARGIN_KB;
    }
    // The limiting factor for this margin is the stack space used by outgoing
    // stack parameters in wasm. They can take up to 16KB (1000 simd
    // parameters, minus register parameters) and are not taken into account
    // by stack checks.
    // TODO(42204615): look into changing the stack check to take outgoing
    // stack parameters into account.
    static_assert(kMaxValueTypeSize == 16);
    static_assert(kV8MaxWasmFunctionParams == 1000);
    return 20;
  }

  friend class StackPool;

  constexpr static uint32_t stack_switch_source_fp_offset() {
    return OFFSET_OF(StackMemory, stack_switch_info_) +
           OFFSET_OF(StackMemory::StackSwitchInfo, source_fp);
  }
  constexpr static uint32_t stack_switch_target_sp_offset() {
    return OFFSET_OF(StackMemory, stack_switch_info_) +
           OFFSET_OF(StackMemory::StackSwitchInfo, target_sp);
  }
  constexpr static uint32_t jmpbuf_offset() {
    return OFFSET_OF(StackMemory, jmpbuf_);
  }
  constexpr static uint32_t current_continuation_offset() {
    return OFFSET_OF(StackMemory, current_cont_);
  }
  constexpr static uint32_t signature_id_offset() {
    return OFFSET_OF(StackMemory, signature_id_);
  }
  constexpr static uint32_t stack_obj_offset() {
    return OFFSET_OF(StackMemory, stack_obj_);
  }
  CanonicalTypeIndex signature_id() { return signature_id_; }
  void set_signature_id(CanonicalTypeIndex id) { signature_id_ = id; }
  const EffectHandlerEntry* effect_handlers() const { return effect_handlers_; }
  void set_effect_handlers(const EffectHandlerEntry* handlers) {
    effect_handlers_ = handlers;
  }
  constexpr static uint32_t arg_buffer_offset() {
    return OFFSET_OF(StackMemory, arg_buffer_);
  }
  void set_arg_buffer(Address addr) { arg_buffer_ = addr; }
  void set_param_types(base::Vector<const CanonicalValueType> types) {
    param_types_ = types;
  }
  base::Vector<const CanonicalValueType> param_types() const {
    return param_types_;
  }
  void bind_arguments(int count) {
    num_bound_args_ += count;
    DCHECK_LE(num_bound_args_, param_types_.size());
  }
  int num_bound_args() const { return num_bound_args_; }
  void clear_bound_args() {
    param_types_ = {};
    arg_buffer_ = kNullAddress;
    num_bound_args_ = 0;
  }
  Address central_stack_sp() const { return central_stack_sp_; }
  void set_central_stack_sp(Address sp) { central_stack_sp_ = sp; }
  bool has_frames() const {
    return !((jmpbuf_.state == JumpBuffer::Suspended &&
              jmpbuf_.fp == kNullAddress) ||
             jmpbuf_.state == JumpBuffer::Retired);
  }

 private:
  // This constructor allocates a new stack segment.
  StackMemory();
  explicit StackMemory(size_t initial_size);

  // Overload to represent a view of the libc stack.
  StackMemory(uint8_t* limit, size_t size);

  Address ShrinkSegment();
  void IterateWasmFXRoots(v8::internal::RootVisitor* v);

  uint8_t* limit_;
  size_t size_;
  bool owned_;
  JumpBuffer jmpbuf_;
  // Effect handler slice of the {resume*} site that switched out of this stack
  // (pointing into that site's WasmCode::meta_data_), or nullptr if the site
  // has no handlers. Placed next to {jmpbuf_} for cache locality on switch and
  // suspend lookups.
  //
  // Only non-null while this stack is {Inactive} with either a WASM frame
  // directly on top (x64 inlined resume) or a WASM_STACK_EXIT frame on top
  // (out-of-line resume / resume_throw / resume_throw_ref): set in
  // {wasm::resume_wasmfx_stack} from the slice argument passed by the resume
  // site, and cleared on every {Inactive -> Active} transition in
  // {wasm::SwitchStacks} (return, suspend-to, cross-stack exception unwind) as
  // well as in {StackMemory::Reset()}. {switch} keeps it on purpose, since the
  // prompt's top frame stays in place.
  // Because the slice belongs to that WASM frame (top frame on x64 inlined
  // resume, or immediate caller of WASM_STACK_EXIT):
  //  - the handler PC is "return PC of that frame + handler_delta";
  //  - that frame keeps the owning WasmCode alive via
  //    WasmEngine::ReportLiveCodeFromStackForGC, so no reference is held here.
  // See docs/wasm/stack-switching.md for the full sandbox safety invariants.
  const EffectHandlerEntry* effect_handlers_ = nullptr;
  // Stable ID.
  int id_;
  // Index of this stack in the global Isolate::wasm_stacks() vector. This
  // allows us to add and remove from the vector in constant time (see
  // return_switch()).
  size_t index_;
  // Top of the central stack when this stack becomes inactive.
  Address central_stack_sp_ = kNullAddress;
  StackSwitchInfo stack_switch_info_;
  StackSegment* first_segment_ = nullptr;
  StackSegment* active_segment_ = nullptr;
  // WasmFX specific fields below.
  // Last continuation object created from this stack. The code traps if we
  // attempt to resume it with any other continuation object.
  Tagged<WasmContinuationObject> current_cont_ = {};
  Tagged<WasmFuncRef> func_ref_ = {};
  Tagged<WasmStackObject> stack_obj_ = {};
  // Param type vector, populated lazily on first {cont.bind} with >0 args
  // (or {cont.new}) to know which bound arguments are references and need to be
  // visited by the GC. The memory is owned by the type canonicalizer.
  base::Vector<const CanonicalValueType> param_types_;
  Address arg_buffer_ = kNullAddress;
  int num_bound_args_ = 0;
  // Signature of {current_cont_}. This field is set when the stack is suspended
  // or switched out of, and compared to the continuation type immediate when
  // the continuation is consumed, in order to enforce type safety if
  // continuation objects are corrupted inside the sandbox. Continuations are
  // not castable so the canonical signature index must match exactly.
  CanonicalTypeIndex signature_id_{kInvalidCanonicalIndex};

  // Generational state for optimizing minor GC root iteration on suspended
  // stacks.
  bool contains_only_old_pointers_ = false;
  // When adding fields here, also check if it needs to be cleared in
  // StackMemory::Reset() when the stack is moved to the stack pool after
  // retiring.
};

constexpr int kStackSpOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, sp);
constexpr int kStackFpOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, fp);
constexpr int kStackPcOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, pc);
constexpr int kStackLimitOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, stack_limit);
constexpr int kStackParentOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, parent);
constexpr int kStackStateOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, state);

// A pool of "finished" stacks, i.e. stacks whose last frame have returned and
// whose memory can be reused for new suspendable computations.
class V8_EXPORT_PRIVATE StackPool {
 public:
  StackPool() = default;
  StackPool(const StackPool&) = delete;
  StackPool& operator=(const StackPool&) = delete;

  // Gets a stack from the free list if one exists, else allocates it.
  // When {min_usable_size} > 0, ensures the initial segment has at least
  // {min_usable_size} bytes above {jslimit()}, or returns nullptr if that
  // exceeds the configured stack size limit.
  std::unique_ptr<StackMemory> GetOrAllocate(size_t min_usable_size = 0);
  // Adds a finished stack to the free list.
  void Add(std::unique_ptr<StackMemory> stack);
  // Free the stack memories and empty the freelist.
  void ReleaseFinishedStacks();
  size_t Size() const;

 private:
  std::vector<std::unique_ptr<StackMemory>> freelist_;
  // Oversized stacks are not pooled for reuse, but their destruction is
  // deferred until the next GetOrAllocate() or ReleaseFinishedStacks() call
  // because Add() may be called while still running on the retired stack.
  std::vector<std::unique_ptr<StackMemory>> deferred_free_;
  size_t size_ = 0;
};

using WasmFXArgBufferCallback =
    base::FunctionRef<void(size_t value_index, int offset)>;

template <typename T>
int IterateWasmFXArgBuffer(base::Vector<const T> types,
                           WasmFXArgBufferCallback callback) {
  int offset = 0;
  // There can be an unknown number of bound arguments for a given cont target.
  // So we place the arguments from right to left in the buffer so that their
  // offsets only depend on the remaining unbound arguments.
  for (int i = static_cast<int>(types.size()) - 1; i >= 0; i--) {
    int param_size = types[i].value_kind_full_size();
    offset = RoundUp(offset, param_size);
    callback(i, offset);
    offset += param_size;
  }
  return offset;
}

template <typename T>
std::pair<int, int> GetBufferSizeAndAlignmentFor(base::Vector<const T> types) {
  int alignment = kSystemPointerSize;
  int size = IterateWasmFXArgBuffer(types, [&](size_t index, int offset) {
    alignment = std::max(alignment, types[index].value_kind_full_size());
  });
  return {size, alignment};
}

}  // namespace v8::internal::wasm

#endif  // V8_WASM_STACKS_H_
