// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <memory>
#include <vector>

#include "include/cppgc/allocation.h"
#include "include/cppgc/garbage-collected.h"
#include "include/cppgc/persistent.h"
#include "include/libplatform/libplatform.h"
#include "include/v8-context.h"
#include "include/v8-cppgc.h"
#include "include/v8-local-handle.h"
#include "include/v8-metrics.h"
#include "include/v8-object.h"
#include "include/v8-statistics.h"
#include "include/v8-traced-handle.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/heap/cppgc-js/cpp-heap.h"
#include "src/heap/heap-controller.h"
#include "src/objects/objects-inl.h"
#include "test/common/flag-utils.h"
#include "test/unittests/heap/cppgc-js/unified-heap-utils.h"
#include "test/unittests/heap/heap-utils.h"

namespace v8::internal {

namespace {

class Wrappable final : public cppgc::GarbageCollected<Wrappable> {
 public:
  static size_t destructor_callcount;

  ~Wrappable() { destructor_callcount++; }

  void Trace(cppgc::Visitor* visitor) const { visitor->Trace(wrapper_); }

  void SetWrapper(v8::Isolate* isolate, v8::Local<v8::Object> wrapper) {
    wrapper_.Reset(isolate, wrapper);
  }

  TracedReference<v8::Object>& wrapper() { return wrapper_; }

 private:
  TracedReference<v8::Object> wrapper_;
};

size_t Wrappable::destructor_callcount = 0;

class UnifiedHeapNoConservativeStackScanTest
    : public WithUnifiedHeap<WithContextMixin<
          WithHeapInternals<WithInternalIsolateMixin<WithIsolateScopeMixin<
              WithIsolateMixin<WithCppHeapNoConservativeStackScan<
                  WithDefaultPlatformMixin<::testing::Test>>>>>>>> {
 public:
  void EmptyMessageQueues() {
    while (v8::platform::PumpMessageLoop(
        V8::GetCurrentPlatform(), v8_isolate(),
        v8::platform::MessageLoopBehavior::kDoNotWait)) {
    }
  }
};

V8_NOINLINE void AppendNewWrappableToVector(
    cppgc::AllocationHandle& allocation_handle,
    std::vector<Wrappable*>& container, uint32_t additional_bytes = 0,
    cppgc::WeakPersistent<Wrappable>* weak_out = nullptr) {
  auto* obj = cppgc::MakeGarbageCollected<Wrappable>(
      allocation_handle, cppgc::AdditionalBytes(additional_bytes));
  if (weak_out) {
    *weak_out = obj;
  }
  container.push_back(obj);
}

}  // namespace

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       JSOnlyMajorGCWithStackAndCppHeapCollectedInTask) {
  FlagScope<bool> expose_gc(&v8_flags.expose_gc, true);
  EXPECT_EQ(cppgc::Heap::StackSupport::kNoConservativeStackScan,
            cpp_heap().stack_support());
  EXPECT_FALSE(heap()->CanCollectCppHeapWithStack());
  EXPECT_EQ(nullptr, heap()->memory_reducer());

  Wrappable::destructor_callcount = 0;

  // Simulate an embedder (such as PDFium) keeping CppHeap pointers inside an
  // on-stack STL container whose backing buffer is heap-allocated and thus
  // invisible to conservative stack scanning.
  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  on_stack_container.reserve(4);
  cppgc::WeakPersistent<Wrappable> weak_cpp_holder;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_cpp_holder);
  ASSERT_TRUE(weak_cpp_holder);

  v8::Global<v8::Object> weak_js_holder;
  {
    v8::HandleScope scope(v8_isolate());
    v8::Local<v8::Object> js_obj = v8::Object::New(v8_isolate());
    weak_js_holder.Reset(v8_isolate(), js_obj);
    weak_js_holder.SetWeak();
  }
  ASSERT_FALSE(weak_js_holder.IsEmpty());

  const int initial_ms_count = heap()->ms_count();

  // Major GCs with stack run synchronously for JS (reclaiming dead JS objects)
  // while skipping CppHeap collection and scheduling a non-nestable task.
  CollectGarbageWithEmbedderStack();
  EXPECT_GT(heap()->ms_count(), initial_ms_count);
  if (!v8_flags.conservative_stack_scanning) {
    // With V8 conservative stack scanning enabled, stale pointers on the stack
    // may retain js_obj during a GC with stack.
    EXPECT_TRUE(weak_js_holder.IsEmpty());
  }
  EXPECT_EQ(0u, Wrappable::destructor_callcount);
  EXPECT_TRUE(weak_cpp_holder);

  InvokeMemoryReducingMajorGCs();
  v8_isolate()->RequestGarbageCollectionForTesting(
      v8::Isolate::kFullGarbageCollection,
      cppgc::EmbedderStackState::kMayContainHeapPointers);
  EXPECT_EQ(0u, Wrappable::destructor_callcount);
  EXPECT_TRUE(weak_cpp_holder);

  // Returning to the event loop after clearing the on-stack container runs the
  // non-nestable stackless GC task and reclaims the CppHeap object. Because
  // RequestGarbageCollectionForTesting() above was a forced GC, the deferred
  // task preserves forced semantics and sweeps CppHeap atomically.
  on_stack_container.clear();
  EmptyMessageQueues();
  EXPECT_FALSE(cpp_heap().AsBase().sweeper().IsSweepingInProgress());

  EXPECT_TRUE(weak_js_holder.IsEmpty());
  EXPECT_FALSE(weak_cpp_holder);
  EXPECT_EQ(1u, Wrappable::destructor_callcount);

  // Explicit stackless GC (`StackState::kNoHeapPointers`) collects CppHeap
  // synchronously and cancels any pending stackless task.
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_cpp_holder);
  CollectGarbageWithEmbedderStack();
  on_stack_container.clear();
  ASSERT_TRUE(weak_cpp_holder);
  CollectGarbageWithoutEmbedderStack(cppgc::Heap::SweepingType::kAtomic);
  EXPECT_FALSE(weak_cpp_holder);
  EXPECT_EQ(2u, Wrappable::destructor_callcount);

  const int ms_count_after_stackless = heap()->ms_count();
  EmptyMessageQueues();
  EXPECT_EQ(ms_count_after_stackless, heap()->ms_count());
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       TracedHandlesPreservedAcrossJSOnlyMajorGC) {
  Wrappable::destructor_callcount = 0;

  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  cppgc::WeakPersistent<Wrappable> weak_cpp_holder;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_cpp_holder);
  ASSERT_TRUE(weak_cpp_holder);

  v8::Global<v8::Object> weak_js_holder;
  {
    v8::HandleScope scope(v8_isolate());
    v8::Local<v8::Context> ctx = v8_isolate()->GetCurrentContext();
    v8::Local<v8::Object> js_obj = v8::Object::New(v8_isolate());
    CHECK(js_obj
              ->Set(ctx, v8::String::NewFromUtf8Literal(v8_isolate(), "k"),
                    v8::Integer::New(v8_isolate(), 42))
              .FromJust());
    on_stack_container[0]->SetWrapper(v8_isolate(), js_obj);
    weak_js_holder.Reset(v8_isolate(), js_obj);
    weak_js_holder.SetWeak();
  }

  // JS-only Major GC with stack must treat TracedHandles as strong roots so the
  // JS object referenced by the uncollected Wrappable survives and is updated.
  CollectGarbageWithEmbedderStack();
  EXPECT_TRUE(weak_cpp_holder);
  EXPECT_FALSE(weak_js_holder.IsEmpty());
  {
    v8::HandleScope scope(v8_isolate());
    v8::Local<v8::Context> ctx = v8_isolate()->GetCurrentContext();
    v8::Local<v8::Object> js_obj =
        on_stack_container[0]->wrapper().Get(v8_isolate());
    ASSERT_FALSE(js_obj.IsEmpty());
    v8::Local<v8::Value> val =
        js_obj->Get(ctx, v8::String::NewFromUtf8Literal(v8_isolate(), "k"))
            .ToLocalChecked();
    EXPECT_EQ(42, val->Int32Value(ctx).FromJust());
  }

  // Once the on-stack container is cleared and the stackless task runs, both
  // the CppHeap object and the JS object are reclaimed.
  on_stack_container.clear();
  EmptyMessageQueues();
  cpp_heap().AsBase().sweeper().FinishIfRunning();

  EXPECT_FALSE(weak_cpp_holder);
  EXPECT_EQ(1u, Wrappable::destructor_callcount);
  EXPECT_TRUE(weak_js_holder.IsEmpty());
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       JSWrappersPreservedAcrossJSOnlyMajorGC) {
  Wrappable::destructor_callcount = 0;

  auto* live_wrappable =
      cppgc::MakeGarbageCollected<Wrappable>(allocation_handle());
  cppgc::WeakPersistent<Wrappable> weak_live(live_wrappable);
  v8::Global<v8::Object> live_js_wrapper;
  {
    v8::HandleScope scope(v8_isolate());
    live_js_wrapper.Reset(
        v8_isolate(), WrapperHelper::CreateWrapper(
                          v8_isolate()->GetCurrentContext(), live_wrappable));
  }

  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  cppgc::WeakPersistent<Wrappable> weak_dead;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_dead);
  v8::Global<v8::Object> dead_js_wrapper;
  {
    v8::HandleScope scope(v8_isolate());
    v8::Local<v8::Object> wrapper = WrapperHelper::CreateWrapper(
        v8_isolate()->GetCurrentContext(), on_stack_container[0]);
    dead_js_wrapper.Reset(v8_isolate(), wrapper);
    dead_js_wrapper.SetWeak();
  }

  // JS-only Major GC reclaims the dead JS wrapper while keeping the live JS
  // wrapper (and its CHPT entry) and both CppHeap objects intact.
  CollectGarbageWithEmbedderStack();
  if (!v8_flags.conservative_stack_scanning) {
    // With V8 conservative stack scanning enabled, stale pointers on the stack
    // may retain dead_js_wrapper during a GC with stack.
    EXPECT_TRUE(dead_js_wrapper.IsEmpty());
  }
  EXPECT_TRUE(weak_live);
  EXPECT_TRUE(weak_dead);
  EXPECT_EQ(0u, Wrappable::destructor_callcount);
  {
    v8::HandleScope scope(v8_isolate());
    EXPECT_EQ(live_wrappable,
              WrapperHelper::UnwrapAs<Wrappable>(
                  v8_isolate(), live_js_wrapper.Get(v8_isolate())));
  }

  // Stackless GC task reclaims dead_wrappable while live_wrappable survives.
  on_stack_container.clear();
  EmptyMessageQueues();
  cpp_heap().AsBase().sweeper().FinishIfRunning();
  EXPECT_TRUE(dead_js_wrapper.IsEmpty());
  EXPECT_TRUE(weak_live);
  EXPECT_FALSE(weak_dead);
  EXPECT_EQ(1u, Wrappable::destructor_callcount);
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       CppHeapAllocationPressureSchedulesStacklessTask) {
  if (v8_flags.stress_concurrent_allocation) return;

  Wrappable::destructor_callcount = 0;
  static constexpr uint32_t kAllocationSize = 256 * KB;
  static constexpr size_t kNumAllocations = 16;

  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  on_stack_container.reserve(kNumAllocations + 1);
  cppgc::WeakPersistent<Wrappable> weak_holder;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_holder);

  const size_t current_old = heap()->OldGenerationConsumedBytes();
  const size_t current_global = heap()->GlobalConsumedBytes();
  heap()->limits()->SetAllocationLimit(current_old + kAllocationSize,
                                       current_global + kAllocationSize);

  for (size_t i = 0; i < kNumAllocations; ++i) {
    AppendNewWrappableToVector(allocation_handle(), on_stack_container,
                               kAllocationSize);
  }

  // C++ allocations exceeding the global limit must not collect CppHeap
  // synchronously on stack, and incremental marking must stay disabled.
  EXPECT_FALSE(heap()->incremental_marking()->IsMarking());
  EXPECT_EQ(0u, Wrappable::destructor_callcount);
  EXPECT_TRUE(weak_holder);

  const size_t expected_collected = on_stack_container.size();
  on_stack_container.clear();
  EmptyMessageQueues();
  cpp_heap().AsBase().sweeper().FinishIfRunning();

  EXPECT_FALSE(weak_holder);
  EXPECT_EQ(expected_collected, Wrappable::destructor_callcount);
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       MinorGCAllowedSynchronouslyAndCppgcYoungGenDisabled) {
  if (v8_flags.single_generation || v8_flags.gc_global ||
      v8_flags.stress_concurrent_allocation || v8_flags.gc_interval >= 0 ||
      v8_flags.random_gc_interval > 0) {
    return;
  }
  ManualGCScope manual_gc_scope(i_isolate());
#if defined(CPPGC_YOUNG_GENERATION)
  FlagScope<bool> enable_cppgc_young_gen(&v8_flags.cppgc_young_generation,
                                         true);
#endif  // defined(CPPGC_YOUNG_GENERATION)

  CollectGarbageWithoutEmbedderStack(cppgc::Heap::SweepingType::kAtomic);
  EXPECT_FALSE(cpp_heap().generational_gc_supported());

  Wrappable::destructor_callcount = 0;
  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  cppgc::WeakPersistent<Wrappable> weak_holder;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_holder);

  const GCEpoch initial_gc_count = heap()->gc_count();
  const int initial_ms_count = heap()->ms_count();

  {
    v8::HandleScope inner_scope(v8_isolate());
    v8::Object::New(v8_isolate());
  }

  CollectYoungGarbageWithEmbedderStack();
  EXPECT_GT(heap()->gc_count(), initial_gc_count);
  EXPECT_EQ(initial_ms_count, heap()->ms_count());
  EXPECT_EQ(0u, Wrappable::destructor_callcount);
  EXPECT_TRUE(weak_holder);

  on_stack_container.clear();
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       MetricsRecorderHandlesJSOnlyAndUnifiedMajorGC) {
  class TestMetricsRecorder final : public v8::metrics::Recorder {
   public:
    void AddMainThreadEvent(
        const v8::metrics::GarbageCollectionFullCycle& event, ContextId) final {
      full_cycles.push_back(event);
    }
    std::vector<v8::metrics::GarbageCollectionFullCycle> full_cycles;
  };

  auto recorder = std::make_shared<TestMetricsRecorder>();
  v8_isolate()->SetMetricsRecorder(recorder);

  CollectGarbageWithEmbedderStack();
  heap()->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  ASSERT_GE(recorder->full_cycles.size(), 1u);
  EXPECT_EQ(
      -1,
      recorder->full_cycles.back().total_cpp.total_wall_clock_duration_in_us);

  const size_t cycles_before_task = recorder->full_cycles.size();
  EmptyMessageQueues();
  heap()->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);
  ASSERT_GT(recorder->full_cycles.size(), cycles_before_task);
  EXPECT_GE(
      recorder->full_cycles.back().total_cpp.total_wall_clock_duration_in_us,
      0);
}

TEST_F(UnifiedHeapNoConservativeStackScanTest, JSOnlyMajorGCInEfficiencyMode) {
  Wrappable::destructor_callcount = 0;

  v8_isolate()->SetPriority(v8::Isolate::Priority::kBestEffort);

  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  cppgc::WeakPersistent<Wrappable> weak_holder;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_holder);
  ASSERT_TRUE(weak_holder);

  const int initial_ms_count = heap()->ms_count();
  // In efficiency mode, MarkCompactCollector starts without background threads
  // and re-enables them for the atomic pause via ReEnableConcurrentMarking().
  // With CppHeap tracing skipped, this must not dereference a null marker.
  CollectGarbageWithEmbedderStack();
  EXPECT_GT(heap()->ms_count(), initial_ms_count);
  EXPECT_EQ(0u, Wrappable::destructor_callcount);
  EXPECT_TRUE(weak_holder);

  on_stack_container.clear();
  EmptyMessageQueues();
  cpp_heap().AsBase().sweeper().FinishIfRunning();
  EXPECT_FALSE(weak_holder);
  EXPECT_EQ(1u, Wrappable::destructor_callcount);
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       ExternalMemoryPressureTriggersGC) {
  if (v8_flags.stress_concurrent_allocation) return;

  Wrappable::destructor_callcount = 0;

  CPPGC_PLUGIN_IGNORE("for testing")
  std::vector<Wrappable*> on_stack_container;
  cppgc::WeakPersistent<Wrappable> weak_holder;
  AppendNewWrappableToVector(allocation_handle(), on_stack_container, 0,
                             &weak_holder);
  ASSERT_TRUE(weak_holder);

  constexpr size_t kStepBytes = 256 * KB;
  const size_t current_old = heap()->OldGenerationConsumedBytes();
  const size_t current_global = heap()->GlobalConsumedBytes();
  heap()->limits()->SetAllocationLimit(current_old + kStepBytes,
                                       current_global + kStepBytes);

  const int initial_ms_count = heap()->ms_count();
  v8::ExternalMemoryAccounter accounter;
  constexpr size_t kMaxSteps = 16;
  size_t reported_bytes = 0;
  for (size_t i = 0; i < kMaxSteps && heap()->ms_count() == initial_ms_count;
       ++i) {
    accounter.Increase(v8_isolate(), kStepBytes);
    reported_bytes += kStepBytes;
  }
  accounter.Decrease(v8_isolate(), reported_bytes);

  EXPECT_GT(heap()->ms_count(), initial_ms_count);
  EXPECT_TRUE(weak_holder);
  EXPECT_EQ(0u, Wrappable::destructor_callcount);

  on_stack_container.clear();
  EmptyMessageQueues();
  cpp_heap().AsBase().sweeper().FinishIfRunning();
  EXPECT_FALSE(weak_holder);
  EXPECT_EQ(1u, Wrappable::destructor_callcount);
}

TEST_F(UnifiedHeapNoConservativeStackScanTest,
       MeasureMemoryCollectsCppHeapInSingleStacklessGC) {
  if (v8_flags.stress_concurrent_allocation || v8_flags.gc_interval >= 0 ||
      v8_flags.random_gc_interval > 0) {
    return;
  }
  ManualGCScope manual_gc_scope(i_isolate());

  class TestDelegate final : public v8::MeasureMemoryDelegate {
   public:
    explicit TestDelegate(bool* completed) : completed_(completed) {}
    bool ShouldMeasure(v8::Local<v8::Context>) final { return true; }
    void MeasurementComplete(Result result) final { *completed_ = true; }

   private:
    bool* completed_;
  };

  Wrappable::destructor_callcount = 0;
  cppgc::WeakPersistent<Wrappable> weak_holder;
  {
    CPPGC_PLUGIN_IGNORE("for testing")
    std::vector<Wrappable*> container;
    AppendNewWrappableToVector(allocation_handle(), container, 0, &weak_holder);
  }
  ASSERT_TRUE(weak_holder);

  const int initial_ms_count = heap()->ms_count();
  bool completed = false;
  v8_isolate()->MeasureMemory(std::make_unique<TestDelegate>(&completed),
                              v8::MeasureMemoryExecution::kEager);
  EmptyMessageQueues();
  cpp_heap().AsBase().sweeper().FinishIfRunning();

  EXPECT_TRUE(completed);
  EXPECT_EQ(initial_ms_count + 1, heap()->ms_count());
  EXPECT_FALSE(weak_holder);
  EXPECT_EQ(1u, Wrappable::destructor_callcount);
}

}  // namespace v8::internal
