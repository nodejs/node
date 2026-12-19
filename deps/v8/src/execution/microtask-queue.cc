// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/microtask-queue.h"

#include <algorithm>
#include <cstddef>
#include <optional>

#include "include/cppgc/allocation.h"
#include "include/cppgc/visitor.h"
#include "include/v8-cppgc.h"
#include "src/api/api-inl.h"
#include "src/base/logging.h"
#include "src/execution/isolate-inl.h"
#include "src/handles/handle-scope-implementer-inl.h"
#include "src/handles/handles-inl.h"
#include "src/heap/heap-inl.h"
#include "src/objects/microtask-inl.h"
#include "src/objects/promise-inl.h"
#include "src/objects/script-inl.h"
#include "src/objects/shared-function-info-inl.h"
#include "src/objects/visitors.h"
#include "src/roots/roots-inl.h"
#include "src/tracing/trace-event.h"

namespace v8 {
namespace internal {

const size_t MicrotaskQueue::kRingBufferOffset =
    OFFSET_OF(MicrotaskQueue, ring_buffer_);
const size_t MicrotaskQueue::kCapacityOffset =
    OFFSET_OF(MicrotaskQueue, capacity_);
const size_t MicrotaskQueue::kSizeOffset = OFFSET_OF(MicrotaskQueue, size_);
const size_t MicrotaskQueue::kStartOffset = OFFSET_OF(MicrotaskQueue, start_);
const size_t MicrotaskQueue::kFinishedMicrotaskCountOffset =
    OFFSET_OF(MicrotaskQueue, finished_microtask_count_);

const intptr_t MicrotaskQueue::kMinimumCapacity = 8;

// static
void MicrotaskQueue::SetUpDefaultMicrotaskQueue(Isolate* isolate) {
  DCHECK_NULL(isolate->default_microtask_queue());

  cppgc::AllocationHandle& handle =
      isolate->heap()->v8_cpp_heap()->GetAllocationHandle();
  MicrotaskQueue* microtask_queue =
      cppgc::MakeGarbageCollected<MicrotaskQueue>(handle);
  isolate->RegisterMicrotaskQueue(microtask_queue);
  isolate->set_default_microtask_queue(microtask_queue);
}

// static
MicrotaskQueue* MicrotaskQueue::New(Isolate* isolate) {
  DCHECK_NOT_NULL(isolate->default_microtask_queue());

  cppgc::AllocationHandle& handle =
      isolate->heap()->v8_cpp_heap()->GetAllocationHandle();
  MicrotaskQueue* microtask_queue =
      cppgc::MakeGarbageCollected<MicrotaskQueue>(handle);

  isolate->RegisterMicrotaskQueue(microtask_queue);

  return microtask_queue;
}

MicrotaskQueue::MicrotaskQueue() = default;

MicrotaskQueue::~MicrotaskQueue() {
  delete[] ring_buffer_;
}

void MicrotaskQueue::Trace(cppgc::Visitor* visitor) const {
  v8::MicrotaskQueue::Trace(visitor);
}

// static
Address MicrotaskQueue::CallEnqueueMicrotask(Isolate* isolate,
                                             intptr_t microtask_queue_pointer,
                                             Address raw_microtask) {
  Tagged<Microtask> microtask = Cast<Microtask>(Tagged<Object>(raw_microtask));
  reinterpret_cast<MicrotaskQueue*>(microtask_queue_pointer)
      ->EnqueueMicrotask(microtask);
  return Smi::zero().ptr();
}

void MicrotaskQueue::EnqueueMicrotask(v8::Isolate* v8_isolate,
                                      v8::Local<Function> function) {
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  HandleScope scope(isolate);
  DirectHandle<CallableTask> microtask = isolate->factory()->NewCallableTask(
      Utils::OpenDirectHandle(*function), isolate->native_context());
  EnqueueMicrotask(*microtask);
}

void MicrotaskQueue::EnqueueMicrotask(v8::Isolate* v8_isolate,
                                      v8::MicrotaskCallback callback,
                                      void* data) {
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  HandleScope scope(isolate);
  DirectHandle<CallbackTask> microtask = isolate->factory()->NewCallbackTask(
      isolate->factory()->NewForeign<kMicrotaskCallbackTag>(
          reinterpret_cast<Address>(callback)),
      isolate->factory()->NewForeign<kMicrotaskCallbackDataTag>(
          reinterpret_cast<Address>(data)));
  EnqueueMicrotask(*microtask);
}

void MicrotaskQueue::EnqueueMicrotask(v8::Isolate* v8_isolate,
                                      v8::MicrotaskCallbackWithData callback,
                                      v8::Local<v8::Data> data) {
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  HandleScope scope(isolate);
  DirectHandle<CallbackTask> microtask = isolate->factory()->NewCallbackTask(
      isolate->factory()->NewForeign<kMicrotaskCallbackTag>(
          reinterpret_cast<Address>(callback)),
      Utils::OpenDirectHandle(*data));
  EnqueueMicrotask(*microtask);
}

void MicrotaskQueue::EnqueueMicrotask(Tagged<Microtask> microtask) {
  if (size_ == capacity_) {
    // Keep the capacity of |ring_buffer_| power of 2, so that the JIT
    // implementation can calculate the modulo easily.
    intptr_t new_capacity = std::max(kMinimumCapacity, capacity_ << 1);
    ResizeBuffer(new_capacity);
  }

  DCHECK_LT(size_, capacity_);
  ring_buffer_[(start_ + size_) % capacity_] = microtask.ptr();
  ++size_;
}

bool MicrotaskQueue::ShouldPerformCheckpoint(v8::Isolate* v8_isolate) const {
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  return !IsRunningMicrotasks() && !GetMicrotasksScopeDepth() &&
         !HasMicrotasksSuppressions() &&
         isolate->is_javascript_execution_allowed();
}

void MicrotaskQueue::PerformCheckpointInternal(v8::Isolate* v8_isolate) {
  DCHECK(ShouldPerformCheckpoint(v8_isolate));
  DCHECK(!microtasks_completed_callbacks_cow_.has_value());
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  // Fast path: Checkpoints occur frequently when exiting script or microtask
  // scopes. If there are no microtasks to drain, no completion callbacks to
  // notify, and no kept objects from FinalizationRegistry / WeakRefs to clear,
  // we can bail out immediately and avoid artificial MicrotasksScope setup and
  // RunMicrotasks overhead.
  if (size() == 0 && microtasks_completed_callbacks_.empty() &&
      isolate->heap()->weak_refs_keep_during_job() ==
          ReadOnlyRoots(isolate).undefined_value()) [[likely]] {
    return;
  }
  std::optional<MicrotasksScope> microtasks_scope;
  if (microtasks_policy_ == v8::MicrotasksPolicy::kScoped) {
    // If we're using microtask scopes to schedule microtask execution, V8
    // API calls will check that there's always a microtask scope on the
    // stack. As the microtasks we're about to execute could invoke embedder
    // callbacks which then calls back into V8, we create an artificial
    // microtask scope here to avoid running into the CallDepthScope check.
    microtasks_scope.emplace(v8_isolate, this,
                             v8::MicrotasksScope::kDoNotRunMicrotasks);
  }
  RunMicrotasks(isolate);
  isolate->ClearKeptObjects();
}

namespace {

class SetIsRunningMicrotasks {
 public:
  explicit SetIsRunningMicrotasks(bool* flag) : flag_(flag) {
    DCHECK(!*flag_);
    *flag_ = true;
  }

  ~SetIsRunningMicrotasks() {
    DCHECK(*flag_);
    *flag_ = false;
  }

 private:
  bool* flag_;
};

struct MicrotaskAttribution {
  int script_id = -1;
  int start_pos = -1;
  int end_pos = -1;
  std::unique_ptr<char[]> func_name;
};

MicrotaskAttribution ExtractMicrotaskAttribution(Tagged<Microtask> task) {
  DisallowGarbageCollection no_gc;
  MicrotaskAttribution attr;
  Tagged<SharedFunctionInfo> sfi;
  if (IsAsyncResumeTask(task)) {
    sfi = Cast<AsyncResumeTask>(task)->generator()->function()->shared();
  } else {
    Tagged<Object> target;
    if (IsCallableTask(task)) {
      target = Cast<CallableTask>(task)->callable();
    } else if (IsPromiseReactionJobTask(task)) {
      target = Cast<PromiseReactionJobTask>(task)->handler();
      if (IsJSGeneratorObject(target)) {
        sfi = Cast<JSGeneratorObject>(target)->function()->shared();
      }
    } else {
      return attr;
    }
    if (sfi.is_null()) {
      while (IsJSBoundFunction(target)) {
        target = Cast<JSBoundFunction>(target)->bound_target_function();
      }
      if (!IsJSFunction(target)) {
        return attr;
      }
      sfi = Cast<JSFunction>(target)->shared();
    }
  }
  attr.func_name = sfi->DebugNameCStr();
  attr.start_pos = sfi->StartPosition();
  attr.end_pos = sfi->EndPosition();
  if (IsScript(sfi->script())) {
    attr.script_id = Cast<Script>(sfi->script())->id();
  }
  return attr;
}

// Returns the owning NativeContext for Promise/async microtasks that must run
// on their NativeContext's queue, or null for CallableTask/CallbackTask.
Tagged<NativeContext> TryGetContextBoundMicrotaskNativeContext(
    Tagged<Microtask> task) {
  if (Tagged<PromiseReactionJobTask> reaction; TryCast(task, &reaction)) {
    return reaction->context()->native_context();
  }
  if (Tagged<PromiseResolveThenableJobTask> thenable;
      TryCast(task, &thenable)) {
    return thenable->context()->native_context();
  }
  if (Tagged<AsyncResumeTask> resume; TryCast(task, &resume)) {
    return resume->generator()->context()->native_context();
  }
  DCHECK(IsCallableTask(task) || IsCallbackTask(task));
  return Tagged<NativeContext>();
}

}  // namespace

int MicrotaskQueue::RunMicrotasks(Isolate* isolate) {
  SetIsRunningMicrotasks scope(&is_running_microtasks_);
  v8::Isolate::SuppressMicrotaskExecutionScope suppress(
      reinterpret_cast<v8::Isolate*>(isolate), this);

  if (!size()) {
    OnCompleted(isolate);
    return 0;
  }

  // We should not enter V8 if it's marked for termination.
  DCHECK_IMPLIES(v8_flags.strict_termination_checks,
                 !isolate->is_execution_terminating());
  DCHECK(isolate->is_javascript_execution_allowed());

  intptr_t base_count = finished_microtask_count_;
  HandleScope handle_scope(isolate);
  MaybeDirectHandle<Object> maybe_result;

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  DirectHandle<Object> continuation_preserved_embedder_data(
      isolate->isolate_data()->continuation_preserved_embedder_data(), isolate);
  isolate->isolate_data()->set_continuation_preserved_embedder_data(
      ReadOnlyRoots(isolate).undefined_value());
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

  int processed_microtask_count;
  {
    HandleScopeImplementer::EnteredContextRewindScope rewind_scope(
        isolate->handle_scope_implementer());
    TRACE_EVENT_BEGIN("v8.execute", "RunMicrotasks");
    {
      TRACE_EVENT_CALL_STATS_SCOPED(isolate, "v8", "V8.RunMicrotasks");
      bool trace_microtasks = false;
      TRACE_EVENT_CATEGORY_GROUP_ENABLED(
          TRACE_DISABLED_BY_DEFAULT("devtools.v8-source-rundown"),
          &trace_microtasks);
      if (trace_microtasks) {
        for (intptr_t i = 0; i < size_; ++i) {
          Address raw_task = ring_buffer_[(start_ + i) % capacity_];
          [[maybe_unused]] auto [script_id, start_pos, end_pos, func_name] =
              ExtractMicrotaskAttribution(
                  Cast<Microtask>(Tagged<Object>(raw_task)));
          TRACE_EVENT_INSTANT(
              TRACE_DISABLED_BY_DEFAULT("devtools.v8-source-rundown"),
              "v8.runMicrotask", "scriptId", script_id, "functionName",
              func_name ? func_name.get() : "", "startPosition", start_pos,
              "endPosition", end_pos);
        }
      }
      maybe_result = Execution::TryRunMicrotasks(isolate, this);
      processed_microtask_count =
          static_cast<int>(finished_microtask_count_ - base_count);
    }
    TRACE_EVENT_END("v8.execute", "microtask_count", processed_microtask_count);
  }

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  isolate->isolate_data()->set_continuation_preserved_embedder_data(
      *continuation_preserved_embedder_data);
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

  if (isolate->is_execution_terminating()) {
    DCHECK(isolate->has_exception());
    DCHECK(maybe_result.is_null());
    delete[] ring_buffer_;
    ring_buffer_ = nullptr;
    capacity_ = 0;
    size_ = 0;
    start_ = 0;
    isolate->OnTerminationDuringRunMicrotasks();
    OnCompleted(isolate);
    return -1;
  }

  DCHECK_EQ(0, size());
  OnCompleted(isolate);

  return processed_microtask_count;
}

void MicrotaskQueue::IterateMicrotasks(RootVisitor* visitor) {
  if (size_) {
    // Iterate pending Microtasks as root objects to avoid the write barrier for
    // all single Microtask. If this hurts the GC performance, use a FixedArray.
    visitor->VisitRootPointers(
        Root::kMicroTasks, nullptr, FullObjectSlot(ring_buffer_ + start_),
        FullObjectSlot(ring_buffer_ + std::min(start_ + size_, capacity_)));
    visitor->VisitRootPointers(
        Root::kMicroTasks, nullptr, FullObjectSlot(ring_buffer_),
        FullObjectSlot(ring_buffer_ + std::max(start_ + size_ - capacity_,
                                               static_cast<intptr_t>(0))));
  }

  if (capacity_ <= kMinimumCapacity) {
    return;
  }

  intptr_t new_capacity = capacity_;
  while (new_capacity > 2 * size_) {
    new_capacity >>= 1;
  }
  new_capacity = std::max(new_capacity, kMinimumCapacity);
  if (new_capacity < capacity_) {
    ResizeBuffer(new_capacity);
  }
}

void MicrotaskQueue::ClearMicrotasks() {
  delete[] ring_buffer_;
  ring_buffer_ = nullptr;
  capacity_ = 0;
  size_ = 0;
  start_ = 0;
}

void MicrotaskQueue::MoveMicrotasksForContext(
    Tagged<NativeContext> native_context, MicrotaskQueue* target) {
  DisallowGarbageCollection no_gc;
  DCHECK(!IsRunningMicrotasks());
  DCHECK_NOT_NULL(target);
  if (size_ == 0 || target == this) return;

  intptr_t write_index = 0;
  for (intptr_t i = 0; i < size_; ++i) {
    Address raw_task = ring_buffer_[(start_ + i) % capacity_];
    Tagged<Microtask> task = Cast<Microtask>(Tagged<Object>(raw_task));
    if (TryGetContextBoundMicrotaskNativeContext(task) == native_context) {
      target->EnqueueMicrotask(task);
    } else {
      ring_buffer_[(start_ + write_index) % capacity_] = raw_task;
      ++write_index;
    }
  }
  size_ = write_index;
}

void MicrotaskQueue::AddMicrotasksCompletedCallback(
    MicrotasksCompletedCallbackWithData callback, void* data) {
  std::vector<CallbackWithData>* microtasks_completed_callbacks =
      &microtasks_completed_callbacks_;
  if (is_running_completed_callbacks_) {
    if (!microtasks_completed_callbacks_cow_.has_value()) {
      microtasks_completed_callbacks_cow_.emplace(
          microtasks_completed_callbacks_);
    }
    // Use the COW vector if we are iterating the callbacks right now.
    microtasks_completed_callbacks =
        &microtasks_completed_callbacks_cow_.value();
  }

  CallbackWithData callback_with_data(callback, data);
  const auto pos =
      std::find(microtasks_completed_callbacks->begin(),
                microtasks_completed_callbacks->end(), callback_with_data);
  if (pos != microtasks_completed_callbacks->end()) {
    return;
  }
  microtasks_completed_callbacks->push_back(callback_with_data);
}

void MicrotaskQueue::RemoveMicrotasksCompletedCallback(
    MicrotasksCompletedCallbackWithData callback, void* data) {
  std::vector<CallbackWithData>* microtasks_completed_callbacks =
      &microtasks_completed_callbacks_;
  if (is_running_completed_callbacks_) {
    if (!microtasks_completed_callbacks_cow_.has_value()) {
      microtasks_completed_callbacks_cow_.emplace(
          microtasks_completed_callbacks_);
    }
    // Use the COW vector if we are iterating the callbacks right now.
    microtasks_completed_callbacks =
        &microtasks_completed_callbacks_cow_.value();
  }

  CallbackWithData callback_with_data(callback, data);
  const auto pos =
      std::find(microtasks_completed_callbacks->begin(),
                microtasks_completed_callbacks->end(), callback_with_data);
  if (pos == microtasks_completed_callbacks->end()) {
    return;
  }
  microtasks_completed_callbacks->erase(pos);
}

void MicrotaskQueue::OnCompleted(Isolate* isolate) {
  DCHECK_IMPLIES(microtasks_completed_callbacks_.empty(),
                 !microtasks_completed_callbacks_cow_.has_value());
  if (microtasks_completed_callbacks_.empty()) [[likely]] {
    return;
  }

  is_running_completed_callbacks_ = true;
  for (auto& callback : microtasks_completed_callbacks_) {
    callback.first(reinterpret_cast<v8::Isolate*>(isolate), callback.second);
  }
  is_running_completed_callbacks_ = false;
  if (microtasks_completed_callbacks_cow_.has_value()) [[unlikely]] {
    microtasks_completed_callbacks_ =
        std::move(microtasks_completed_callbacks_cow_.value());
    microtasks_completed_callbacks_cow_.reset();
  }
}

Tagged<Microtask> MicrotaskQueue::get(intptr_t index) const {
  DCHECK_LT(index, size_);
  Tagged<Object> microtask(ring_buffer_[(index + start_) % capacity_]);
  return Cast<Microtask>(microtask);
}

void MicrotaskQueue::ResizeBuffer(intptr_t new_capacity) {
  DCHECK_LE(size_, new_capacity);
  Address* new_ring_buffer = new Address[new_capacity];
  for (intptr_t i = 0; i < size_; ++i) {
    new_ring_buffer[i] = ring_buffer_[(start_ + i) % capacity_];
  }

  delete[] ring_buffer_;
  ring_buffer_ = new_ring_buffer;
  capacity_ = new_capacity;
  start_ = 0;
}

}  // namespace internal
}  // namespace v8
