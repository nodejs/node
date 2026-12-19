// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/gc-tracer.h"

#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "include/v8-metrics.h"
#include "src/base/platform/platform.h"
#include "src/common/globals.h"
#include "src/execution/isolate.h"
#include "src/flags/flags.h"
#include "src/heap/array-buffer-sweeper.h"
#include "src/heap/cppgc-internal/object-allocator.h"
#include "src/heap/cppgc-internal/stats-collector.h"
#include "src/heap/cppgc-js/cpp-heap.h"
#include "src/heap/gc-tracer-inl.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8::internal {

using GCTracerTest = TestWithContext;

namespace {

void SampleAllocation(GCTracer* tracer, base::TimeTicks time,
                      size_t per_space_counter_bytes) {
  // Increment counters of all spaces.
  tracer->SampleAllocation(time, per_space_counter_bytes,
                           per_space_counter_bytes, per_space_counter_bytes,
                           per_space_counter_bytes);
}

enum class StartTracingMode {
  kAtomic,
  kIncremental,
  kIncrementalStart,
  kIncrementalEnterPause,
};

void StartTracing(GCTracer* tracer, GarbageCollector collector,
                  StartTracingMode mode,
                  std::optional<base::TimeTicks> time = {}) {
  DCHECK_IMPLIES(mode != StartTracingMode::kAtomic,
                 collector != GarbageCollector::SCAVENGER);
  // Start the cycle for incremental marking.
  if (mode == StartTracingMode::kIncremental ||
      mode == StartTracingMode::kIncrementalStart) {
    tracer->StartCycle(collector, GarbageCollectionReason::kTesting,
                       "collector unittest",
                       GCTracer::MarkingType::kIncremental);
  }
  // If just that was requested, no more to be done.
  if (mode == StartTracingMode::kIncrementalStart) return;
  // Else, we enter the observable pause.
  tracer->StartObservablePause(time.value_or(base::TimeTicks::Now()));
  // Start an atomic GC cycle.
  if (mode == StartTracingMode::kAtomic) {
    tracer->StartCycle(collector, GarbageCollectionReason::kTesting,
                       "collector unittest", GCTracer::MarkingType::kAtomic);
  }
  // We enter the atomic pause.
  tracer->StartAtomicPause();
  // Update the current event for an incremental GC cycle.
  if (mode != StartTracingMode::kAtomic) {
    tracer->UpdateCurrentEvent(GarbageCollectionReason::kTesting,
                               "collector unittest");
  }
}

void StopTracing(Heap* heap, GarbageCollector collector,
                 std::optional<base::TimeTicks> time = {}) {
  GCTracer* tracer = heap->tracer();
  tracer->StopAtomicPause();
  tracer->StopObservablePause(collector, time.value_or(base::TimeTicks::Now()));
  switch (collector) {
    case GarbageCollector::SCAVENGER:
      tracer->NotifyYoungSweepingCompletedAndStopCycleIfFinished();
      break;
    case GarbageCollector::MARK_COMPACTOR: {
      CppHeap* cpp_heap = heap->cpp_heap();
      cpp_heap->object_allocator().ResetLinearAllocationBuffers();
      cppgc::internal::StatsCollector* stats_collector =
          cpp_heap->stats_collector();
      stats_collector->NotifyMarkingStarted(
          cppgc::internal::CollectionType::kMajor,
          cppgc::Heap::MarkingType::kAtomic,
          cppgc::internal::MarkingConfig::IsForcedGC::kNotForced);
      stats_collector->NotifyMarkingCompleted(0);
      stats_collector->NotifySweepingCompleted(
          cppgc::Heap::SweepingType::kAtomic);
      tracer->NotifyFullSweepingCompletedAndStopCycleIfFinished();
      break;
    }
  }
}

}  // namespace

TEST_F(GCTracerTest, PerGenerationAllocationThroughput) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  tracer->allocation_time_ = base::TimeTicks();

  const int time1 = 100;
  const size_t counter1 = 1000;
  SampleAllocation(tracer, base::TimeTicks::FromMsTicksForTesting(time1),
                   counter1);
  const int time2 = 200;
  const size_t counter2 = 2000;
  SampleAllocation(tracer, base::TimeTicks::FromMsTicksForTesting(time2),
                   counter2);
  const size_t expected_throughput1 = counter2 / time2 * (1.0 - exp2(-2.0));
  EXPECT_EQ(expected_throughput1,
            static_cast<size_t>(
                tracer->NewSpaceAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(
      expected_throughput1,
      static_cast<size_t>(
          tracer->OldGenerationAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(expected_throughput1,
            static_cast<size_t>(
                tracer->EmbedderAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(expected_throughput1,
            static_cast<size_t>(
                tracer->ExternalAllocationThroughputInBytesPerMillisecond()));
  const int time3 = 1000;
  const size_t counter3 = 30000;
  SampleAllocation(tracer, base::TimeTicks::FromMsTicksForTesting(time3),
                   counter3);
  const size_t expected_throughput2 =
      (counter3 - counter2) / (time3 - time2) * (1.0 - exp2(-8.0)) +
      exp2(-8.0) * expected_throughput1;
  EXPECT_GE(expected_throughput2, expected_throughput1);
  EXPECT_LE(expected_throughput2, (counter3 - counter2) / (time3 - time2));
  EXPECT_EQ(expected_throughput2,
            static_cast<size_t>(
                tracer->NewSpaceAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(
      expected_throughput2,
      static_cast<size_t>(
          tracer->OldGenerationAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(expected_throughput2,
            static_cast<size_t>(
                tracer->EmbedderAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(expected_throughput2,
            static_cast<size_t>(
                tracer->ExternalAllocationThroughputInBytesPerMillisecond()));

  const int time4 = 2000;
  const size_t counter4 = 31000;
  SampleAllocation(tracer, base::TimeTicks::FromMsTicksForTesting(time4),
                   counter4);
  // rate4 = 1 byte/ms, which is less than expected_throughput2 (~34),
  // so we use decrease_decay = 1000ms.
  // decay_exponent = -1000/1000 = -1.0
  const double rate4 =
      static_cast<double>(counter4 - counter3) / (time4 - time3);
  // Decrease allocation throughput now to 1 byte/ms.
  EXPECT_EQ(rate4, 1.0);
  // Decrease decay is 1s, so exponent is -1s/1s = -1.0.
  const size_t expected_throughput3 =
      rate4 * (1.0 - exp2(-1.0)) + exp2(-1.0) * expected_throughput2;
  EXPECT_LT(expected_throughput3, expected_throughput2);
  EXPECT_GT(expected_throughput3, rate4);
  EXPECT_EQ(expected_throughput3,
            static_cast<size_t>(
                tracer->NewSpaceAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(
      expected_throughput3,
      static_cast<size_t>(
          tracer->OldGenerationAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(expected_throughput3,
            static_cast<size_t>(
                tracer->EmbedderAllocationThroughputInBytesPerMillisecond()));
  EXPECT_EQ(expected_throughput3,
            static_cast<size_t>(
                tracer->ExternalAllocationThroughputInBytesPerMillisecond()));
}

TEST_F(GCTracerTest, LowAllocationRateWithZeroEmbedderAllocation) {
  if (v8_flags.stress_incremental_marking) return;
  Heap* heap = i_isolate()->heap();
  GCTracer* tracer = heap->tracer();
  tracer->ResetForTesting();
  tracer->allocation_time_ = base::TimeTicks();

  // Two samples 100 ms apart. Young and old generation allocate a little;
  // the embedder (CppHeap) and external memory allocate nothing at all, as
  // in an embedder that never uses cppgc (e.g. Node.js without node:vm).
  tracer->SampleAllocation(base::TimeTicks::FromMsTicksForTesting(0), 0, 0, 0,
                           0);
  tracer->SampleAllocation(base::TimeTicks::FromMsTicksForTesting(100), 100,
                           100, 0, 0);

  EXPECT_DOUBLE_EQ(0.0,
                   tracer->EmbedderAllocationThroughputInBytesPerMillisecond());
  EXPECT_TRUE(heap->HasLowAllocationRate());
}

TEST_F(GCTracerTest, HighAllocationRateWithEmbedderAllocation) {
  if (v8_flags.stress_incremental_marking) return;
  Heap* heap = i_isolate()->heap();
  GCTracer* tracer = heap->tracer();
  tracer->ResetForTesting();
  tracer->allocation_time_ = base::TimeTicks();

  // Same as above, but the embedder allocates heavily: 1 GB over 100 ms is
  // ~10^7 B/ms, so the embedder term must still report a high allocation
  // rate (mu = 200000 / (10^7 + 200000) < 0.993).
  tracer->SampleAllocation(base::TimeTicks::FromMsTicksForTesting(0), 0, 0, 0,
                           0);
  tracer->SampleAllocation(base::TimeTicks::FromMsTicksForTesting(100), 100,
                           100, size_t{1} << 30, 0);

  EXPECT_GT(tracer->EmbedderAllocationThroughputInBytesPerMillisecond(), 0.0);
  EXPECT_FALSE(heap->HasLowAllocationRate());
}

TEST_F(GCTracerTest, RegularScope) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();

  EXPECT_EQ(base::TimeDelta(),
            tracer->current_.scopes[GCTracer::Scope::MC_MARK]);
  // Sample not added because the cycle has not started.
  tracer->AddScopeSample(GCTracer::Scope::MC_MARK,
                         base::TimeDelta::FromMilliseconds(10));
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kAtomic);
  tracer->AddScopeSample(GCTracer::Scope::MC_MARK,
                         base::TimeDelta::FromMilliseconds(100));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(100),
            tracer->current_.scopes[GCTracer::Scope::MC_MARK]);
}

TEST_F(GCTracerTest, IncrementalScope) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();

  EXPECT_EQ(base::TimeDelta(),
            tracer->current_.scopes[GCTracer::Scope::MC_INCREMENTAL]);
  // Sample is added because its ScopeId is listed as incremental sample.
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(100));
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncremental);
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(100));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(200),
            tracer->current_.scopes[GCTracer::Scope::MC_INCREMENTAL]);
}

TEST_F(GCTracerTest, IncrementalMarkingDetails) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();

  // Round 1.
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(50));
  // Scavenger has no impact on incremental marking details.
  StartTracing(tracer, GarbageCollector::SCAVENGER, StartTracingMode::kAtomic);
  StopTracing(i_isolate()->heap(), GarbageCollector::SCAVENGER);
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncremental);
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(100));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(100),
            tracer->current_.incremental_scopes[GCTracer::Scope::MC_INCREMENTAL]
                .longest_step);
  EXPECT_EQ(2,
            tracer->current_.incremental_scopes[GCTracer::Scope::MC_INCREMENTAL]
                .steps);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(150),
            tracer->current_.incremental_scopes[GCTracer::Scope::MC_INCREMENTAL]
                .duration);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(150),
            tracer->current_.scopes[GCTracer::Scope::MC_INCREMENTAL]);

  // Round 2. Numbers should be reset.
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(13));
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(15));
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncremental);
  tracer->AddScopeSample(GCTracer::Scope::MC_INCREMENTAL,
                         base::TimeDelta::FromMilliseconds(122));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(122),
            tracer->current_.incremental_scopes[GCTracer::Scope::MC_INCREMENTAL]
                .longest_step);
  EXPECT_EQ(3,
            tracer->current_.incremental_scopes[GCTracer::Scope::MC_INCREMENTAL]
                .steps);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(150),
            tracer->current_.incremental_scopes[GCTracer::Scope::MC_INCREMENTAL]
                .duration);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(150),
            tracer->current_.scopes[GCTracer::Scope::MC_INCREMENTAL]);
}

TEST_F(GCTracerTest, IncrementalMarkingSpeed) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  tracer->previous_mark_compact_end_time_ = base::TimeTicks();

  // Round 1.
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncrementalStart,
               base::TimeTicks::FromMsTicksForTesting(0));
  // 1000000 bytes in 100ms.
  tracer->AddIncrementalMarkingStep(100, 1000000);
  EXPECT_EQ(1000000 / 100,
            tracer->IncrementalMarkingSpeedInBytesPerMillisecond());
  // 1000000 bytes in 100ms.
  tracer->AddIncrementalMarkingStep(100, 1000000);
  EXPECT_EQ(1000000 / 100,
            tracer->IncrementalMarkingSpeedInBytesPerMillisecond());
  // 1000000 bytes in 100ms.
  tracer->AddIncrementalMarkingStep(100, 1000000);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(300),
            tracer->current_.incremental_marking_duration);
  EXPECT_EQ(3000000u, tracer->current_.incremental_marking_bytes);
  EXPECT_EQ(1000000 / 100,
            tracer->IncrementalMarkingSpeedInBytesPerMillisecond());
  // 1000000 bytes in 100ms.
  tracer->AddIncrementalMarkingStep(100, 1000000);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(400),
            tracer->current_.incremental_marking_duration);
  EXPECT_EQ(4000000u, tracer->current_.incremental_marking_bytes);
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncrementalEnterPause,
               base::TimeTicks::FromMsTicksForTesting(500));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR,
              base::TimeTicks::FromMsTicksForTesting(600));
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(400),
            tracer->current_.incremental_marking_duration);
  EXPECT_EQ(4000000u, tracer->current_.incremental_marking_bytes);
  EXPECT_EQ(1000000 / 100,
            tracer->IncrementalMarkingSpeedInBytesPerMillisecond());

  // Round 2.
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncrementalStart,
               base::TimeTicks::FromMsTicksForTesting(700));
  tracer->AddIncrementalMarkingStep(2000, 1000);
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncrementalEnterPause,
               base::TimeTicks::FromMsTicksForTesting(3000));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR,
              base::TimeTicks::FromMsTicksForTesting(3100));
  EXPECT_DOUBLE_EQ((4000000.0 / 400 + 1000.0 / 2000) / 2,
                   static_cast<double>(
                       tracer->IncrementalMarkingSpeedInBytesPerMillisecond()));
}

TEST_F(GCTracerTest, MutatorUtilization) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  tracer->previous_mark_compact_end_time_ = base::TimeTicks();

  // Mark-compact #1 ended at 200ms and took 100ms.
  tracer->RecordMutatorUtilization(base::TimeTicks::FromMsTicksForTesting(200),
                                   base::TimeDelta::FromMilliseconds(100));
  // Average mark-compact time = 100ms.
  // Average mutator time = 100ms.
  EXPECT_DOUBLE_EQ(0.5, tracer->CurrentMarkCompactMutatorUtilization());
  EXPECT_DOUBLE_EQ(0.5, tracer->AverageMarkCompactMutatorUtilization());

  // Mark-compact #2 ended at 400ms and took 100ms.
  tracer->RecordMutatorUtilization(base::TimeTicks::FromMsTicksForTesting(400),
                                   base::TimeDelta::FromMilliseconds(100));
  // Average mark-compact time = 100ms * 0.5 + 100ms * 0.5.
  // Average mutator time = 100ms * 0.5 + 100ms * 0.5.
  EXPECT_DOUBLE_EQ(0.5, tracer->CurrentMarkCompactMutatorUtilization());
  EXPECT_DOUBLE_EQ(0.5, tracer->AverageMarkCompactMutatorUtilization());

  // Mark-compact #3 ended at 600ms and took 200ms.
  tracer->RecordMutatorUtilization(base::TimeTicks::FromMsTicksForTesting(600),
                                   base::TimeDelta::FromMilliseconds(200));
  // Average mark-compact time = 100ms * 0.5 + 200ms * 0.5.
  // Average mutator time = 100ms * 0.5 + 0ms * 0.5.
  EXPECT_DOUBLE_EQ(0.0, tracer->CurrentMarkCompactMutatorUtilization());
  EXPECT_DOUBLE_EQ(50.0 / 200.0,
                   tracer->AverageMarkCompactMutatorUtilization());

  // Mark-compact #4 ended at 800ms and took 0ms.
  tracer->RecordMutatorUtilization(base::TimeTicks::FromMsTicksForTesting(800),
                                   base::TimeDelta());
  // Average mark-compact time = 150ms * 0.5 + 0ms * 0.5.
  // Average mutator time = 50ms * 0.5 + 200ms * 0.5.
  EXPECT_DOUBLE_EQ(1.0, tracer->CurrentMarkCompactMutatorUtilization());
  EXPECT_DOUBLE_EQ(125.0 / 200.0,
                   tracer->AverageMarkCompactMutatorUtilization());
}

TEST_F(GCTracerTest, BackgroundScavengerScope) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  StartTracing(tracer, GarbageCollector::SCAVENGER, StartTracingMode::kAtomic);
  tracer->AddScopeSample(
      GCTracer::Scope::SCAVENGER_BACKGROUND_SCAVENGE_PARALLEL,
      base::TimeDelta::FromMilliseconds(10));
  tracer->AddScopeSample(
      GCTracer::Scope::SCAVENGER_BACKGROUND_SCAVENGE_PARALLEL,
      base::TimeDelta::FromMilliseconds(1));
  StopTracing(i_isolate()->heap(), GarbageCollector::SCAVENGER);
  EXPECT_EQ(
      base::TimeDelta::FromMilliseconds(11),
      tracer->current_
          .scopes[GCTracer::Scope::SCAVENGER_BACKGROUND_SCAVENGE_PARALLEL]);
}

TEST_F(GCTracerTest, BackgroundMajorMCScope) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncrementalStart);
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_MARKING,
                         base::TimeDelta::FromMilliseconds(100));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_SWEEPING,
                         base::TimeDelta::FromMilliseconds(200));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_MARKING,
                         base::TimeDelta::FromMilliseconds(10));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_SWEEPING,
                         base::TimeDelta::FromMilliseconds(20));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_MARKING,
                         base::TimeDelta::FromMilliseconds(1));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_SWEEPING,
                         base::TimeDelta::FromMilliseconds(2));
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kIncrementalEnterPause);
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_EVACUATE_COPY,
                         base::TimeDelta::FromMilliseconds(30));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_EVACUATE_COPY,
                         base::TimeDelta::FromMilliseconds(3));
  tracer->AddScopeSample(
      GCTracer::Scope::MC_BACKGROUND_EVACUATE_UPDATE_POINTERS,
      base::TimeDelta::FromMilliseconds(40));
  tracer->AddScopeSample(
      GCTracer::Scope::MC_BACKGROUND_EVACUATE_UPDATE_POINTERS,
      base::TimeDelta::FromMilliseconds(4));
  StopTracing(i_isolate()->heap(), GarbageCollector::MARK_COMPACTOR);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(111),
            tracer->current_.scopes[GCTracer::Scope::MC_BACKGROUND_MARKING]);
  EXPECT_EQ(base::TimeDelta::FromMilliseconds(222),
            tracer->current_.scopes[GCTracer::Scope::MC_BACKGROUND_SWEEPING]);
  EXPECT_EQ(
      base::TimeDelta::FromMilliseconds(33),
      tracer->current_.scopes[GCTracer::Scope::MC_BACKGROUND_EVACUATE_COPY]);
  EXPECT_EQ(
      base::TimeDelta::FromMilliseconds(44),
      tracer->current_
          .scopes[GCTracer::Scope::MC_BACKGROUND_EVACUATE_UPDATE_POINTERS]);
}

class ThreadWithBackgroundScope final : public base::Thread {
 public:
  explicit ThreadWithBackgroundScope(GCTracer* tracer)
      : Thread(Options("ThreadWithBackgroundScope")), tracer_(tracer) {}
  void Run() override {
    GCTracer::Scope scope(tracer_, GCTracer::Scope::MC_BACKGROUND_MARKING,
                          ThreadKind::kBackground);
  }

 private:
  GCTracer* tracer_;
};

TEST_F(GCTracerTest, MultithreadedBackgroundScope) {
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  ThreadWithBackgroundScope thread1(tracer);
  ThreadWithBackgroundScope thread2(tracer);
  tracer->ResetForTesting();
  CHECK(thread1.Start());
  CHECK(thread2.Start());
  tracer->FetchBackgroundCounters();

  thread1.Join();
  thread2.Join();
  tracer->FetchBackgroundCounters();

  EXPECT_LE(base::TimeDelta(),
            tracer->current_.scopes[GCTracer::Scope::MC_BACKGROUND_MARKING]);
}

class GcHistogram {
 public:
  static void* CreateHistogram(const char* name, int min, int max,
                               size_t buckets) {
    histograms_[name] = std::unique_ptr<GcHistogram>(new GcHistogram());
    return histograms_[name].get();
  }

  static void AddHistogramSample(void* histogram, int sample) {
    if (histograms_.empty()) return;
    static_cast<GcHistogram*>(histogram)->samples_.push_back(sample);
  }

  static GcHistogram* Get(const char* name) { return histograms_[name].get(); }

  static void CleanUp() { histograms_.clear(); }

  int Total() const {
    int result = 0;
    for (int i : samples_) {
      result += i;
    }
    return result;
  }

  int Count() const { return static_cast<int>(samples_.size()); }

 private:
  std::vector<int> samples_;
  static std::map<std::string, std::unique_ptr<GcHistogram>> histograms_;
};

std::map<std::string, std::unique_ptr<GcHistogram>> GcHistogram::histograms_ =
    std::map<std::string, std::unique_ptr<GcHistogram>>();

TEST_F(GCTracerTest, RecordMarkCompactHistograms) {
  if (v8_flags.stress_incremental_marking) return;
  isolate()->SetCreateHistogramFunction(&GcHistogram::CreateHistogram);
  isolate()->SetAddHistogramSampleFunction(&GcHistogram::AddHistogramSample);
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  tracer->current_.scopes[GCTracer::Scope::MC_CLEAR] =
      base::TimeDelta::FromMilliseconds(1);
  tracer->current_.scopes[GCTracer::Scope::MC_EPILOGUE] =
      base::TimeDelta::FromMilliseconds(2);
  tracer->current_.scopes[GCTracer::Scope::MC_EVACUATE] =
      base::TimeDelta::FromMilliseconds(3);
  tracer->current_.scopes[GCTracer::Scope::MC_FINISH] =
      base::TimeDelta::FromMilliseconds(4);
  tracer->current_.scopes[GCTracer::Scope::MC_MARK] =
      base::TimeDelta::FromMilliseconds(5);
  tracer->current_.scopes[GCTracer::Scope::MC_PROLOGUE] =
      base::TimeDelta::FromMilliseconds(6);
  tracer->current_.scopes[GCTracer::Scope::MC_SWEEP] =
      base::TimeDelta::FromMilliseconds(7);
  tracer->RecordGCPhasesHistograms(
      GCTracer::RecordGCPhasesInfo::Mode::Finalize);
  EXPECT_EQ(1, GcHistogram::Get("V8.GCFinalizeMC.Clear")->Total());
  EXPECT_EQ(2, GcHistogram::Get("V8.GCFinalizeMC.Epilogue")->Total());
  EXPECT_EQ(3, GcHistogram::Get("V8.GCFinalizeMC.Evacuate")->Total());
  EXPECT_EQ(4, GcHistogram::Get("V8.GCFinalizeMC.Finish")->Total());
  EXPECT_EQ(5, GcHistogram::Get("V8.GCFinalizeMC.Mark")->Total());
  EXPECT_EQ(6, GcHistogram::Get("V8.GCFinalizeMC.Prologue")->Total());
  EXPECT_EQ(7, GcHistogram::Get("V8.GCFinalizeMC.Sweep")->Total());
  GcHistogram::CleanUp();
}

TEST_F(GCTracerTest, RecordScavengerHistograms) {
  if (v8_flags.stress_incremental_marking) return;
  isolate()->SetCreateHistogramFunction(&GcHistogram::CreateHistogram);
  isolate()->SetAddHistogramSampleFunction(&GcHistogram::AddHistogramSample);
  GCTracer* tracer = i_isolate()->heap()->tracer();
  tracer->ResetForTesting();
  tracer->current_.scopes[GCTracer::Scope::SCAVENGER_SCAVENGE_ROOTS] =
      base::TimeDelta::FromMilliseconds(1);
  tracer->current_.scopes[GCTracer::Scope::SCAVENGER_SCAVENGE_PARALLEL] =
      base::TimeDelta::FromMilliseconds(2);
  tracer->RecordGCPhasesHistograms(
      GCTracer::RecordGCPhasesInfo::Mode::Scavenger);
  EXPECT_EQ(1, GcHistogram::Get("V8.GCScavenger.ScavengeRoots")->Total());
  EXPECT_EQ(2, GcHistogram::Get("V8.GCScavenger.ScavengeMain")->Total());
  GcHistogram::CleanUp();
}

TEST_F(GCTracerTest, CyclePriorities) {
  using Priority = v8::Isolate::Priority;
  if (v8_flags.stress_incremental_marking) return;
  GCTracer* tracer = i_isolate()->heap()->tracer();
  CHECK_EQ(i_isolate()->priority(), Priority::kUserBlocking);
  tracer->ResetForTesting();
  EXPECT_TRUE(tracer->current_.priority.has_value());
  EXPECT_EQ(tracer->current_.priority, Priority::kUserBlocking);
  // Setting the same priority again doesn't change the cycle priority.
  i_isolate()->SetPriority(Priority::kUserBlocking);
  EXPECT_TRUE(tracer->current_.priority.has_value());
  EXPECT_EQ(tracer->current_.priority, Priority::kUserBlocking);
  // Setting a different priority resets the cycle priority.
  i_isolate()->SetPriority(Priority::kUserVisible);
  EXPECT_FALSE(tracer->current_.priority.has_value());
  tracer->ResetForTesting();
  // Initial cycle priority is the same as the isolate priority.
  EXPECT_TRUE(tracer->current_.priority.has_value());
  EXPECT_EQ(tracer->current_.priority, Priority::kUserVisible);
  // Undoing a priority change doesn't restore a cycle priority.
  i_isolate()->SetPriority(Priority::kUserBlocking);
  i_isolate()->SetPriority(Priority::kUserVisible);
  EXPECT_FALSE(tracer->current_.priority.has_value());
}

namespace {

class FullCycleMetricsRecorder final : public v8::metrics::Recorder {
 public:
  void AddMainThreadEvent(const v8::metrics::GarbageCollectionFullCycle& event,
                          ContextId context_id) override {
    events_.push_back(event);
  }

  const std::vector<v8::metrics::GarbageCollectionFullCycle>& events() const {
    return events_;
  }

 private:
  std::vector<v8::metrics::GarbageCollectionFullCycle> events_;
};

class YoungCycleMetricsRecorder final : public v8::metrics::Recorder {
 public:
  void AddMainThreadEvent(const v8::metrics::GarbageCollectionYoungCycle& event,
                          ContextId context_id) override {
    events_.push_back(event);
  }

  const std::vector<v8::metrics::GarbageCollectionYoungCycle>& events() const {
    return events_;
  }

 private:
  std::vector<v8::metrics::GarbageCollectionYoungCycle> events_;
};

}  // namespace

TEST_F(GCTracerTest, FullCycleMetricsEndObjectSizeExceedsStart) {
  if (v8_flags.stress_incremental_marking) return;
  auto recorder = std::make_shared<FullCycleMetricsRecorder>();
  isolate()->SetMetricsRecorder(recorder);

  Heap* heap = i_isolate()->heap();
  GCTracer* tracer = heap->tracer();
  tracer->ResetForTesting();

  // Case 1: end_object_size > start_object_size (e.g. alignment fillers added
  // during compaction). bytes_freed and derived rates must clamp to 0.
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kAtomic);
  tracer->current_.start_object_size = 1000;
  tracer->current_.end_object_size = 1008;
  tracer->current_.scopes[GCTracer::Scope::MARK_COMPACTOR] =
      base::TimeDelta::FromMicroseconds(100);
  StopTracing(heap, GarbageCollector::MARK_COMPACTOR);

  ASSERT_EQ(1u, recorder->events().size());
  {
    const v8::metrics::GarbageCollectionFullCycle& event =
        recorder->events().back();
    EXPECT_EQ(1000, event.objects.bytes_before);
    EXPECT_EQ(1008, event.objects.bytes_after);
    EXPECT_EQ(0, event.objects.bytes_freed);
    EXPECT_DOUBLE_EQ(0.0, event.collection_rate_in_percent);
    EXPECT_DOUBLE_EQ(0.0, event.efficiency_in_bytes_per_us);
    EXPECT_DOUBLE_EQ(0.0, event.main_thread_efficiency_in_bytes_per_us);
  }

  // Case 2: start_object_size > end_object_size reports normal freed bytes.
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kAtomic);
  tracer->current_.start_object_size = 1000;
  tracer->current_.end_object_size = 600;
  tracer->current_.scopes[GCTracer::Scope::MARK_COMPACTOR] =
      base::TimeDelta::FromMicroseconds(100);
  StopTracing(heap, GarbageCollector::MARK_COMPACTOR);

  ASSERT_EQ(2u, recorder->events().size());
  {
    const v8::metrics::GarbageCollectionFullCycle& event =
        recorder->events().back();
    EXPECT_EQ(1000, event.objects.bytes_before);
    EXPECT_EQ(600, event.objects.bytes_after);
    EXPECT_EQ(400, event.objects.bytes_freed);
    EXPECT_DOUBLE_EQ(0.4, event.collection_rate_in_percent);
    EXPECT_DOUBLE_EQ(4.0, event.efficiency_in_bytes_per_us);
    EXPECT_DOUBLE_EQ(4.0, event.main_thread_efficiency_in_bytes_per_us);
  }
}

TEST_F(GCTracerTest, FullCycleMetricsIncludesBackgroundArrayBufferSweep) {
  if (v8_flags.stress_incremental_marking) return;
  auto recorder = std::make_shared<FullCycleMetricsRecorder>();
  isolate()->SetMetricsRecorder(recorder);

  Heap* heap = i_isolate()->heap();
  GCTracer* tracer = heap->tracer();
  tracer->ResetForTesting();

  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kAtomic);
  tracer->current_.start_object_size = 1000;
  tracer->current_.end_object_size = 600;
  tracer->AddScopeSample(GCTracer::Scope::MARK_COMPACTOR,
                         base::TimeDelta::FromMicroseconds(100));
  tracer->AddScopeSample(GCTracer::Scope::MC_SWEEP,
                         base::TimeDelta::FromMicroseconds(20));
  tracer->AddScopeSample(GCTracer::Scope::MC_BACKGROUND_SWEEPING,
                         base::TimeDelta::FromMicroseconds(40));
  tracer->NotifyArrayBufferSweepingStarted();

  // Completing regular full sweeping and cppgc must not report the cycle yet
  // while background array buffer sweeping is still in progress.
  StopTracing(heap, GarbageCollector::MARK_COMPACTOR);
  EXPECT_TRUE(recorder->events().empty());

  tracer->AddScopeSample(GCTracer::Scope::BACKGROUND_FULL_ARRAY_BUFFER_SWEEP,
                         base::TimeDelta::FromMicroseconds(30));
  tracer->NotifyArrayBufferSweepingCompleted();

  ASSERT_EQ(1u, recorder->events().size());
  const v8::metrics::GarbageCollectionFullCycle& event =
      recorder->events().back();
  EXPECT_EQ(100, event.main_thread.total_wall_clock_duration_in_us);
  EXPECT_EQ(20, event.main_thread.sweep_wall_clock_duration_in_us);
  EXPECT_EQ(170, event.total.total_wall_clock_duration_in_us);
  EXPECT_EQ(90, event.total.sweep_wall_clock_duration_in_us);
}

TEST_F(GCTracerTest, YoungCycleMetricsIncludesBackgroundArrayBufferSweep) {
  if (v8_flags.stress_incremental_marking) return;
  auto recorder = std::make_shared<YoungCycleMetricsRecorder>();
  isolate()->SetMetricsRecorder(recorder);

  Heap* heap = i_isolate()->heap();
  GCTracer* tracer = heap->tracer();
  tracer->ResetForTesting();

  StartTracing(tracer, GarbageCollector::SCAVENGER, StartTracingMode::kAtomic);
  tracer->current_.young_object_size = 1000;
  tracer->current_.survived_young_object_size = 300;
  tracer->AddScopeSample(GCTracer::Scope::SCAVENGER,
                         base::TimeDelta::FromMicroseconds(100));
  tracer->AddScopeSample(
      GCTracer::Scope::SCAVENGER_BACKGROUND_SCAVENGE_PARALLEL,
      base::TimeDelta::FromMicroseconds(50));
  tracer->NotifyArrayBufferSweepingStarted();

  // Stopping the atomic pause and notifying regular young sweeping must not
  // report the cycle yet while background array buffer sweeping is still in
  // progress.
  StopTracing(heap, GarbageCollector::SCAVENGER);
  EXPECT_TRUE(recorder->events().empty());

  tracer->AddScopeSample(GCTracer::Scope::BACKGROUND_YOUNG_ARRAY_BUFFER_SWEEP,
                         base::TimeDelta::FromMicroseconds(25));
  tracer->NotifyArrayBufferSweepingCompleted();

  ASSERT_EQ(1u, recorder->events().size());
  const v8::metrics::GarbageCollectionYoungCycle& event =
      recorder->events().back();
  EXPECT_EQ(100, event.main_thread_wall_clock_duration_in_us);
  EXPECT_EQ(175, event.total_wall_clock_duration_in_us);
  EXPECT_DOUBLE_EQ(700.0 / 175.0, event.efficiency_in_bytes_per_us);
  EXPECT_DOUBLE_EQ(700.0 / 100.0, event.main_thread_efficiency_in_bytes_per_us);
}

TEST_F(GCTracerTest, YoungCycleMetricsWaitsForConcurrentArrayBufferSweep) {
  if (v8_flags.single_generation || v8_flags.gc_global ||
      v8_flags.stress_incremental_marking || v8_flags.stress_compaction ||
      !v8_flags.concurrent_array_buffer_sweeping) {
    return;
  }
  Heap* heap = i_isolate()->heap();

  ManualGCScope manual_gc_scope(i_isolate());
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
  heap->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);

  auto recorder = std::make_shared<YoungCycleMetricsRecorder>();
  isolate()->SetMetricsRecorder(recorder);

  {
    v8::HandleScope scope(isolate());
    v8::Local<v8::ArrayBuffer> dead = v8::ArrayBuffer::New(isolate(), 64 * KB);
    CHECK(!dead.IsEmpty());
  }

  heap->CollectGarbage(NEW_SPACE, GarbageCollectionReason::kTesting);
  if (!heap->array_buffer_sweeper()->sweeping_in_progress()) {
    GTEST_SKIP() << "Array buffer sweeping finished in the GC pause.";
  }

  // Young cycle must stay open until concurrent array buffer sweeping
  // completes.
  EXPECT_TRUE(recorder->events().empty());

  heap->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);

  ASSERT_EQ(1u, recorder->events().size());
  const v8::metrics::GarbageCollectionYoungCycle& event =
      recorder->events().back();
  EXPECT_GE(event.total_wall_clock_duration_in_us,
            event.main_thread_wall_clock_duration_in_us);
}

TEST_F(GCTracerTest, NestedYoungCycleWithArrayBufferSweepDuringFullSweeping) {
  if (v8_flags.stress_incremental_marking) return;
  class BothCyclesMetricsRecorder final : public v8::metrics::Recorder {
   public:
    void AddMainThreadEvent(
        const v8::metrics::GarbageCollectionFullCycle& event,
        ContextId context_id) override {
      full_events_.push_back(event);
    }
    void AddMainThreadEvent(
        const v8::metrics::GarbageCollectionYoungCycle& event,
        ContextId context_id) override {
      young_events_.push_back(event);
    }
    const std::vector<v8::metrics::GarbageCollectionFullCycle>& full_events()
        const {
      return full_events_;
    }
    const std::vector<v8::metrics::GarbageCollectionYoungCycle>& young_events()
        const {
      return young_events_;
    }

   private:
    std::vector<v8::metrics::GarbageCollectionFullCycle> full_events_;
    std::vector<v8::metrics::GarbageCollectionYoungCycle> young_events_;
  };

  auto recorder = std::make_shared<BothCyclesMetricsRecorder>();
  isolate()->SetMetricsRecorder(recorder);

  Heap* heap = i_isolate()->heap();
  GCTracer* tracer = heap->tracer();
  tracer->ResetForTesting();

  // Start a full GC with concurrent array buffer sweeping; leave old-space
  // sweeping in progress after the atomic pause.
  StartTracing(tracer, GarbageCollector::MARK_COMPACTOR,
               StartTracingMode::kAtomic);
  tracer->AddScopeSample(GCTracer::Scope::MARK_COMPACTOR,
                         base::TimeDelta::FromMicroseconds(100));
  tracer->NotifyArrayBufferSweepingStarted();
  tracer->StopAtomicPause();
  tracer->StopObservablePause(GarbageCollector::MARK_COMPACTOR,
                              base::TimeTicks::Now());
  tracer->StopFullCycleIfFinished();
  EXPECT_TRUE(recorder->full_events().empty());

  // Full array buffer sweeping completes before the nested young GC starts
  // (as enforced by CompleteSweepingYoung).
  tracer->AddScopeSample(GCTracer::Scope::BACKGROUND_FULL_ARRAY_BUFFER_SWEEP,
                         base::TimeDelta::FromMicroseconds(30));
  tracer->NotifyArrayBufferSweepingCompleted();
  EXPECT_TRUE(recorder->full_events().empty());

  // Start a nested young GC with its own concurrent array buffer sweep.
  StartTracing(tracer, GarbageCollector::SCAVENGER, StartTracingMode::kAtomic);
  tracer->AddScopeSample(GCTracer::Scope::SCAVENGER,
                         base::TimeDelta::FromMicroseconds(40));
  tracer->NotifyArrayBufferSweepingStarted();
  StopTracing(heap, GarbageCollector::SCAVENGER);
  EXPECT_TRUE(recorder->young_events().empty());
  EXPECT_TRUE(recorder->full_events().empty());

  // Complete young array buffer sweeping; young cycle finishes and restores
  // the interrupted full cycle.
  tracer->AddScopeSample(GCTracer::Scope::BACKGROUND_YOUNG_ARRAY_BUFFER_SWEEP,
                         base::TimeDelta::FromMicroseconds(15));
  tracer->NotifyArrayBufferSweepingCompleted();
  ASSERT_EQ(1u, recorder->young_events().size());
  EXPECT_EQ(55,
            recorder->young_events().back().total_wall_clock_duration_in_us);
  EXPECT_TRUE(recorder->full_events().empty());

  // Complete full sweeping + cppgc; full cycle finishes with its preserved
  // BACKGROUND_FULL_ARRAY_BUFFER_SWEEP duration.
  CppHeap* cpp_heap = heap->cpp_heap();
  cpp_heap->object_allocator().ResetLinearAllocationBuffers();
  cppgc::internal::StatsCollector* stats_collector =
      cpp_heap->stats_collector();
  stats_collector->NotifyMarkingStarted(
      cppgc::internal::CollectionType::kMajor,
      cppgc::Heap::MarkingType::kAtomic,
      cppgc::internal::MarkingConfig::IsForcedGC::kNotForced);
  stats_collector->NotifyMarkingCompleted(0);
  stats_collector->NotifySweepingCompleted(cppgc::Heap::SweepingType::kAtomic);
  tracer->NotifyFullSweepingCompletedAndStopCycleIfFinished();

  ASSERT_EQ(1u, recorder->full_events().size());
  EXPECT_EQ(
      130,
      recorder->full_events().back().total.total_wall_clock_duration_in_us);
  EXPECT_EQ(
      30, recorder->full_events().back().total.sweep_wall_clock_duration_in_us);
}

}  // namespace v8::internal
