// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/stacks.h"

#include <algorithm>

#include "src/base/platform/platform.h"
#include "src/execution/frames.h"
#include "src/execution/simulator.h"
#include "src/heap/heap-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/objects/code-inl.h"
#include "src/objects/slots-inl.h"
#include "src/utils/utils.h"
#include "src/wasm/wasm-objects.h"

namespace v8::internal::wasm {

namespace {

class YoungPointerTrackingVisitor : public RootVisitor {
 public:
  void VisitRootPointers(Root root, const char* description,
                         FullObjectSlot start, FullObjectSlot end) override {
    if (found_young_) return;
    for (FullObjectSlot slot = start; slot < end; ++slot) {
      Tagged<Object> obj = *slot;
      // Stack slots only hold strong references or Smis; weak references
      // cannot appear on the execution stack.
      if (HAS_STRONG_HEAP_OBJECT_TAG(obj.ptr()) &&
          HeapLayout::InYoungGeneration(obj)) {
        found_young_ = true;
        return;
      }
    }
  }

  bool found_young() const { return found_young_; }

 private:
  bool found_young_ = false;
};

#ifdef DEBUG
class VerifyNoYoungPointersVisitor : public RootVisitor {
 public:
  void VisitRootPointers(Root root, const char* description,
                         FullObjectSlot start, FullObjectSlot end) override {
    for (FullObjectSlot slot = start; slot < end; ++slot) {
      Tagged<Object> obj = *slot;
      DCHECK(!HeapLayout::InYoungGeneration(obj));
    }
  }
};
#endif  // DEBUG

#if V8_OS_WIN && !defined(USE_SIMULATOR)
thread_local uintptr_t central_stack_limit = 0;
#ifdef DEBUG
thread_local bool is_teb_on_central_stack = true;
#endif
#endif  // V8_OS_WIN && !defined(USE_SIMULATOR)

}  // namespace

// static
StackMemory* StackMemory::GetCentralStackView(Isolate* isolate) {
  base::Vector<uint8_t> view = SimulatorStack::GetCentralStackView(isolate);
  return new StackMemory(view.begin(), view.size());
}

void StackMemory::UpdateCentralStackLimit(Isolate* isolate) {
  DCHECK(!owned_);
  base::Vector<uint8_t> view = SimulatorStack::GetCentralStackView(isolate);
  limit_ = view.begin();
  size_ = view.size();
}

StackMemory::~StackMemory() {
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Delete stack #%d\n", id_);
  }
  auto segment = first_segment_;
  while (segment) {
    auto next_segment = segment->next_segment_;
    delete segment;
    segment = next_segment;
  }
}

void* StackMemory::jslimit() const {
  return (active_segment_ ? active_segment_->limit_ : limit_) +
         (owned_ ? StackMemory::JSGrowableStackLimitMarginKB() * KB
                 : SimulatorStack::JSStackLimitMargin());
}

namespace {
size_t DefaultInitialStackSize(size_t page_size) {
  size_t kJsStackSizeKB = v8_flags.wasm_stack_switching_stack_size;
  // v8_flags.stack_size is a size of the central stack and maximum
  // size of a secondary stack to grow.
  const size_t size_limit = v8_flags.stack_size;
  size_t initial_size =
      std::min<size_t>(
          size_limit,
          kJsStackSizeKB + StackMemory::JSGrowableStackLimitMarginKB()) *
      KB;
  DCHECK_GT(initial_size, 0);
  return RoundUp(initial_size, page_size);
}
}  // namespace

StackMemory::StackMemory()
    : StackMemory(DefaultInitialStackSize(
          GetPlatformPageAllocator()->AllocatePageSize())) {}

StackMemory::StackMemory(size_t initial_size) : owned_(true) {
  static std::atomic<int> next_id(1);
  id_ = next_id.fetch_add(1);
  PageAllocator* allocator = GetPlatformPageAllocator();
  auto page_size = allocator->AllocatePageSize();
  DCHECK_GE(initial_size, page_size);
  DCHECK_EQ(initial_size % page_size, 0);
  first_segment_ = new StackSegment(initial_size / page_size);
  active_segment_ = first_segment_;
  size_ = first_segment_->size_;
  limit_ = first_segment_->limit_;
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Allocate stack #%d (limit: %p, base: %p, size: %zu)\n", id_, limit_,
           limit_ + size_, size_);
  }
}

// Overload to represent a view of the libc stack.
StackMemory::StackMemory(uint8_t* limit, size_t size)
    : limit_(limit), size_(size), owned_(false) {
  id_ = 0;
}

StackMemory::StackSegment::StackSegment(size_t pages) {
  DCHECK_GE(pages, 1);
  PageAllocator* allocator = GetPlatformPageAllocator();
  size_t page_size = allocator->AllocatePageSize();
  size_ = pages * page_size;
  // Reserve one guard page before and after the stack memory.
  limit_ = static_cast<uint8_t*>(allocator->AllocatePages(
      nullptr, size_ + 2 * page_size, allocator->AllocatePageSize(),
      PageAllocator::kNoAccess));
  if (limit_ == nullptr || !SetPermissions(allocator, limit_ + page_size, size_,
                                           PageAllocator::kReadWrite)) {
    V8::FatalProcessOutOfMemory(nullptr,
                                "StackMemory::StackSegment::StackSegment");
  }
  limit_ += page_size;
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  // The actual stack memory must be accessible to sandboxed code, so we need
  // to register it as sandbox extension memory here.
  // TODO(saelo): this is probably actually the right thing to do and not
  // unsafe. Consider creating a non-unsafe version of this method.
  SandboxHardwareSupport::RegisterUnsafeSandboxExtensionMemory(
      reinterpret_cast<Address>(limit_), size_);
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
}

StackMemory::StackSegment::~StackSegment() {
  PageAllocator* allocator = GetPlatformPageAllocator();
  size_t page_size = allocator->AllocatePageSize();
  // Stacks are retired while still running on them, which is why
  // {StackPool::Add} defers their destruction. They must never be destroyed
  // while in use.
#ifdef DEBUG
  Address current_sp = GetCurrentStackPosition();
  DCHECK(current_sp < reinterpret_cast<Address>(limit_) ||
         current_sp >= base());
#endif
  // Release the whole reservation, including both guard pages. Only
  // decommitting the pages would keep the address range (and its page tables)
  // reserved forever.
  FreePages(allocator, limit_ - page_size, size_ + 2 * page_size);
}

void StackMemory::IterateWasmFXRoots(v8::internal::RootVisitor* v) {
  if (!v8_flags.wasm_wasmfx) return;
  v->VisitRootPointer(
      Root::kStackRoots, nullptr,
      FullObjectSlot(reinterpret_cast<Address>(&current_cont_)));
  v->VisitRootPointer(Root::kStackRoots, nullptr,
                      FullObjectSlot(reinterpret_cast<Address>(&func_ref_)));
  v->VisitRootPointer(Root::kStackRoots, nullptr,
                      FullObjectSlot(reinterpret_cast<Address>(&stack_obj_)));
  if (num_bound_args_ == 0) return;
  DCHECK(!param_types_.empty());
  IterateWasmFXArgBuffer(param_types_, [this, v](size_t index, int offset) {
    if (static_cast<int>(index) < num_bound_args_ &&
        param_types_[index].is_ref()) {
      v->VisitRootPointer(Root::kStackRoots, "wasm cont ref bound argument",
                          FullObjectSlot(reinterpret_cast<Address>(
                              this->arg_buffer_ + offset)));
    }
  });
}

void StackMemory::Iterate(v8::internal::RootVisitor* v, Isolate* isolate,
                          ThreadLocalTop* thread) {
  if (IsActive()) {
    StackFrameIterator it(isolate, thread,
                          StackFrameIterator::FirstStackOnly{});
    for (; !it.done(); it.Advance()) {
      it.frame()->Iterate(v);
    }
    IterateWasmFXRoots(v);
  } else {
    if (v->collector() == GarbageCollector::SCAVENGER) {
      if (contains_only_old_pointers_) {
#ifdef DEBUG
        VerifyNoYoungPointersVisitor verifier;
        StackFrameIterator it(isolate, this);
        for (; !it.done(); it.Advance()) {
          it.frame()->Iterate(&verifier);
        }
        IterateWasmFXRoots(&verifier);
#endif
        return;
      }

      YoungPointerTrackingVisitor tracking_visitor;
      StackFrameIterator it(isolate, this);
      for (; !it.done(); it.Advance()) {
        it.frame()->Iterate(v);
        it.frame()->Iterate(&tracking_visitor);
      }
      IterateWasmFXRoots(v);
      IterateWasmFXRoots(&tracking_visitor);

      contains_only_old_pointers_ = !tracking_visitor.found_young();
    } else {
      StackFrameIterator it(isolate, this);
      for (; !it.done(); it.Advance()) {
        it.frame()->Iterate(v);
      }
      IterateWasmFXRoots(v);

      // Non-GC passes (e.g. Heap::Verify under --verify-heap) also use
      // non-young-generation visitors. Only set contains_only_old_pointers_ to
      // true during an actual Major GC (Mark-Compact), after which the young
      // generation is guaranteed to be empty.
      if (isolate->heap()->gc_state() == Heap::MARK_COMPACT) {
        contains_only_old_pointers_ = true;
      }
    }
  }
}

bool StackMemory::Grow(Address parent_frame_fp, size_t min_size) {
  DCHECK(owned_);
  while (V8_UNLIKELY(active_segment_->next_segment_ != nullptr &&
                     active_segment_->next_segment_->size_ < min_size)) {
    // If the next segment is too small to fit the evicted frame, remove it.
    StackSegment* to_delete = active_segment_->next_segment_;
    active_segment_->next_segment_ =
        active_segment_->next_segment_->next_segment_;
    if (active_segment_->next_segment_ != nullptr) {
      active_segment_->next_segment_->prev_segment_ = active_segment_;
    }
    delete to_delete;
  }
  if (active_segment_->next_segment_ != nullptr) {
    active_segment_ = active_segment_->next_segment_;
  } else {
    PageAllocator* allocator = GetPlatformPageAllocator();
    auto page_size = allocator->AllocatePageSize();
    const size_t size_limit = RoundUp(v8_flags.stack_size * KB, page_size);
    DCHECK_GE(size_limit, size_);
    size_t room_to_grow = RoundDown(size_limit - size_, page_size);
    min_size = RoundUp(min_size, page_size);
    if (room_to_grow < min_size) {
      if (v8_flags.trace_wasm_stack_switching) {
        PrintF("Stack #%d reached the grow limit %zu bytes\n", id_, size_limit);
      }
      return false;
    }
    size_t new_size =
        std::clamp(2 * active_segment_->size_, min_size, room_to_grow);
    DCHECK_EQ(new_size % page_size, 0);
    auto new_segment = new StackSegment(new_size / page_size);
    new_segment->prev_segment_ = active_segment_;
    active_segment_->next_segment_ = new_segment;
    active_segment_ = new_segment;
  }
  active_segment_->parent_frame_fp = parent_frame_fp;
  size_ += active_segment_->size_;
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Grow stack #%d by %zu bytes (limit: %p, base: %p)\n", id_,
           active_segment_->size_, active_segment_->limit_,
           active_segment_->limit_ + active_segment_->size_);
  }
  SetCurrentThreadStackBounds();
  return true;
}

Address StackMemory::ShrinkSegment() {
  DCHECK(owned_);
  DCHECK_NE(active_segment_->prev_segment_, nullptr);
  Address parent_frame_fp = active_segment_->parent_frame_fp;
  size_ -= active_segment_->size_;
  active_segment_->parent_frame_fp = 0;
  active_segment_ = active_segment_->prev_segment_;
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Shrink stack #%d (limit: %p, base: %p)\n", id_,
           active_segment_->limit_,
           active_segment_->limit_ + active_segment_->size_);
  }
  return parent_frame_fp;
}

Address StackMemory::Shrink() {
  Address parent_frame_fp = ShrinkSegment();
  SetCurrentThreadStackBounds();
  return parent_frame_fp;
}

void StackMemory::ShrinkTo(Address stack_address) {
  DCHECK(owned_);
  DCHECK_NOT_NULL(active_segment_);
  while (active_segment_) {
    if (stack_address <= active_segment_->base() &&
        stack_address >= reinterpret_cast<Address>(active_segment_->limit_)) {
      return;
    }
    ShrinkSegment();
  }
  UNREACHABLE();
}

#if V8_OS_WIN && !defined(USE_SIMULATOR)
void StackMemory::SwitchStackBoundsFromCentral() {
  DCHECK(owned_);
#ifdef DEBUG
  DCHECK(is_teb_on_central_stack);
  is_teb_on_central_stack = false;
#endif
  // Ensure the OS central stack start is cached before overwriting TEB.
  uintptr_t stack_start = base::Stack::GetStackStart();
  uintptr_t limit = base::Stack::GetCommittedStackLimit();
  DCHECK_GE(limit, base::Stack::GetReservedStackLimit());
  DCHECK_LE(limit, stack_start);
  USE(stack_start);
  central_stack_limit = limit;
  base::Stack::SetCurrentThreadStackBounds(this->limit(), this->base());
}

void StackMemory::SetCurrentThreadStackBounds() {
  DCHECK(owned_);
  DCHECK(!is_teb_on_central_stack);
  base::Stack::SetCurrentThreadStackBounds(limit(), base());
}

// static
void StackMemory::RestoreCentralStackBounds() {
#ifdef DEBUG
  DCHECK(!is_teb_on_central_stack);
  is_teb_on_central_stack = true;
#endif
  DCHECK_NE(central_stack_limit, 0);
  base::Stack::SetCurrentThreadStackBounds(central_stack_limit,
                                           base::Stack::GetStackStart());
}
#endif  // V8_OS_WIN && !defined(USE_SIMULATOR)

void StackMemory::Reset() {
  active_segment_ = first_segment_;
  size_ = active_segment_->size_;
  clear_stack_switch_info();
  current_cont_ = {};
  stack_obj_ = {};
  func_ref_ = {};
  arg_buffer_ = kNullAddress;
  num_bound_args_ = 0;
  param_types_ = {};
  signature_id_ = CanonicalTypeIndex{kInvalidCanonicalIndex};
  effect_handlers_ = nullptr;
  contains_only_old_pointers_ = false;
}

std::unique_ptr<StackMemory> StackPool::GetOrAllocate(size_t min_usable_size) {
  for (auto& stack : deferred_free_) {
    size_ -= stack->allocated_size();
  }
  deferred_free_.clear();
  while (v8_flags.wasm_stack_pool_capacity_mb >= 0 &&
         size_ >
             static_cast<size_t>(v8_flags.wasm_stack_pool_capacity_mb) * MB) {
    size_ -= freelist_.back()->allocated_size();
    freelist_.pop_back();
  }
  size_t page_size = GetPlatformPageAllocator()->AllocatePageSize();
  size_t default_size = DefaultInitialStackSize(page_size);
  size_t max_size =
      v8_flags.wasm_growable_stacks
          ? RoundUp(static_cast<size_t>(v8_flags.stack_size) * KB, page_size)
          : default_size;
  size_t required_size = default_size;
  if (min_usable_size > 0) {
    size_t overhead =
        StackMemory::kStackBaseSafetyOffset +
        static_cast<size_t>(StackMemory::JSGrowableStackLimitMarginKB()) * KB;
    if (min_usable_size > max_size || overhead > max_size - min_usable_size) {
      return nullptr;
    }
    required_size =
        std::max(default_size, RoundUp(min_usable_size + overhead, page_size));
  }
  std::unique_ptr<StackMemory> stack;
  if (required_size == default_size && !freelist_.empty()) {
    stack = std::move(freelist_.back());
    freelist_.pop_back();
    size_ -= stack->allocated_size();
    DCHECK_GE(stack->first_segment_->size(), required_size);
    DCHECK_LE(stack->first_segment_->size(), max_size);
  } else {
    stack = std::unique_ptr<StackMemory>(new StackMemory(required_size));
  }
#if DEBUG
  constexpr uint8_t kZapValue = 0xab;
  stack->FillWith(kZapValue);
#endif
  return stack;
}

void StackPool::Add(std::unique_ptr<StackMemory> stack) {
  // Add the stack to the pool regardless of kMaxSize, because the stack might
  // still be in use by the unwinder.
  // Shrink the freelist and free deferred oversized stacks lazily when we get
  // the next stack instead.
  size_ += stack->allocated_size();
  stack->Reset();
  size_t default_size =
      DefaultInitialStackSize(GetPlatformPageAllocator()->AllocatePageSize());
  if (stack->first_segment_->size() > default_size) {
    deferred_free_.push_back(std::move(stack));
  } else {
    freelist_.push_back(std::move(stack));
  }
}

void StackPool::ReleaseFinishedStacks() {
  size_ = 0;
  freelist_.clear();
  deferred_free_.clear();
}

size_t StackPool::Size() const {
  return (freelist_.size() + deferred_free_.size()) *
             sizeof(decltype(freelist_)::value_type) +
         size_;
}

Address StackMemory::GetParentSegmentOldFP(Address child_fp) const {
  for (auto segment = active_segment_; segment;
       segment = segment->prev_segment_) {
    if (reinterpret_cast<Address>(segment->limit_) <= child_fp &&
        child_fp <= segment->base()) {
      return segment->parent_frame_fp;
    }
  }
  return 0;
}

}  // namespace v8::internal::wasm
