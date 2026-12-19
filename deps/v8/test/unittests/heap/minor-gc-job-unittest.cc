// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/minor-gc-job.h"

#include <memory>
#include <vector>

#include "include/libplatform/libplatform.h"
#include "include/v8-metrics.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/heap/heap.h"
#include "src/heap/local-heap.h"
#include "src/init/v8.h"
#include "test/unittests/heap/heap-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8::internal {

namespace {

class MinorGCJobMetricsRecorder final : public v8::metrics::Recorder {
 public:
  void AddMainThreadEvent(const v8::metrics::GarbageCollectionYoungCycle& event,
                          ContextId context_id) override {
    young_cycle_reasons_.push_back(event.reason);
  }

  const std::vector<int>& young_cycle_reasons() const {
    return young_cycle_reasons_;
  }

 private:
  std::vector<int> young_cycle_reasons_;
};

}  // namespace

using MinorGCJobTest = TestWithHeapInternals;

TEST_F(MinorGCJobTest, TaskReportsTaskGCReason) {
  if (v8_flags.single_generation || !v8_flags.minor_gc_task ||
      v8_flags.gc_global) {
    return;
  }

  ManualGCScope manual_gc_scope(i_isolate());
  // Drain any previously scheduled foreground tasks before recording metrics.
  while (
      v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
  }

  auto recorder = std::make_shared<MinorGCJobMetricsRecorder>();
  v8_isolate()->SetMetricsRecorder(recorder);

  minor_gc_job()->TryScheduleTask();
  while (
      v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
  }
  heap()->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);

  ASSERT_EQ(1u, recorder->young_cycle_reasons().size());
  EXPECT_EQ(static_cast<int>(GarbageCollectionReason::kTask),
            recorder->young_cycle_reasons()[0]);
}

TEST_F(MinorGCJobTest, TaskRunsWithoutStack) {
  if (v8_flags.single_generation || !v8_flags.minor_gc_task) {
    return;
  }

  ManualGCScope manual_gc_scope(i_isolate());
  // Drain any previously scheduled foreground tasks before observing GC state.
  while (
      v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
  }

  struct CallbackData {
    Heap* heap;
    std::vector<bool> gc_with_stack;
  };
  CallbackData data{heap(), {}};
  auto gc_epilogue_callback = [](void* raw_data) {
    auto* callback_data = static_cast<CallbackData*>(raw_data);
    callback_data->gc_with_stack.push_back(
        callback_data->heap->IsGCWithStack());
  };

  LocalHeap* local_heap = heap()->main_thread_local_heap();
  local_heap->AddGCEpilogueCallback(gc_epilogue_callback, &data,
                                    GCCallbacksInSafepoint::GCType::kLocal);

  // MinorGCJob posts a non-nestable task, so its GC should run without a stack.
  minor_gc_job()->TryScheduleTask();
  while (
      v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
  }
  EXPECT_TRUE(heap()->IsGCWithStack());
  heap()->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);

  // An explicit stack-state scope from the embedder must still take precedence
  // over the task's implicit stackless scope.
  {
    EmbedderStackStateScope explicit_scope(
        heap(), EmbedderStackStateOrigin::kExplicitInvocation,
        StackState::kMayContainHeapPointers);
    minor_gc_job()->TryScheduleTask();
    while (
        v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
    }
  }
  heap()->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);

  local_heap->RemoveGCEpilogueCallback(gc_epilogue_callback, &data);

  ASSERT_EQ(2u, data.gc_with_stack.size());
  EXPECT_FALSE(data.gc_with_stack[0]);
  EXPECT_TRUE(data.gc_with_stack[1]);
}

}  // namespace v8::internal
