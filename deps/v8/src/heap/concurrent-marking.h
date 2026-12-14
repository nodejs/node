// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_CONCURRENT_MARKING_H_
#define V8_HEAP_CONCURRENT_MARKING_H_

#include <atomic>
#include <memory>
#include <optional>

#include "include/v8-platform.h"
#include "src/base/atomic-utils.h"
#include "src/base/platform/condition-variable.h"
#include "src/heap/marking-visitor.h"
#include "src/heap/marking-worklist.h"
#include "src/heap/memory-measurement.h"
#include "src/heap/slot-set.h"
#include "src/heap/spaces.h"
#include "src/init/v8.h"
#include "src/tasks/cancelable-task.h"
#include "src/utils/allocation.h"
#include "src/utils/utils.h"

namespace v8 {
namespace internal {

class Heap;
class Isolate;
class MutablePage;
class NonAtomicMarkingState;
class WeakObjects;

class V8_EXPORT_PRIVATE ConcurrentMarking {
 public:
  ConcurrentMarking(Heap* heap, WeakObjects* weak_objects);
  ~ConcurrentMarking();

  // Schedules asynchronous job to perform concurrent marking at |priority|.
  // Objects in the heap should not be moved while these are active (can be
  // stopped safely via Stop() or PauseScope).
  void TryScheduleJob(TaskPriority priority = TaskPriority::kUserVisible);

  // Waits for scheduled job to complete.
  void Join();

  // Joins scheduled job for testing.
  void JoinJobForTesting();

  // Preempts ongoing job ASAP. Returns true if concurrent marking was in
  // progress, false otherwise.
  bool Pause();

  // Schedules asynchronous job to perform concurrent marking at |priority| if
  // not already running, otherwise adjusts the number of workers running job
  // and the priority if different from the default kUserVisible.
  void RescheduleJobIfNeeded(
      TaskPriority priority = TaskPriority::kUserVisible);

  // Best-effort check for whether any background marking worker is currently
  // running.
  bool HasActiveWorkers() const { return active_workers_.HasActiveWorkers(); }

  // Flushes native context sizes to the given table of the main thread.
  void FlushNativeContexts(NativeContextStats* main_stats);
  // Flushes memory chunk data.
  void FlushMemoryChunkData();

  // Checks if all threads are stopped.
  bool IsStopped();

  size_t TotalMarkedBytes();

  void set_another_ephemeron_iteration(bool another_ephemeron_iteration) {
    another_ephemeron_iteration_.store(another_ephemeron_iteration);
  }
  bool another_ephemeron_iteration() {
    return another_ephemeron_iteration_.load();
  }

  bool IsWorkLeft() const;

 private:
  struct TaskState;
  class JobTask;

  // Tracks running background workers as a heuristic only. Workers can still
  // spawn or enter right after HasActiveWorkers() returns false, so callers
  // cannot rely on it for correctness; finalization still drains remaining work
  // in the atomic pause.
  class ActiveWorkers final {
   public:
    class V8_NODISCARD Scope final {
     public:
      explicit Scope(ActiveWorkers& active_workers)
          : count_(active_workers.count_) {
        count_.fetch_add(1, std::memory_order_relaxed);
      }

      ~Scope() { count_.fetch_sub(1, std::memory_order_release); }

      Scope(const Scope&) = delete;
      Scope& operator=(const Scope&) = delete;

     private:
      std::atomic<size_t>& count_;
    };

    bool HasActiveWorkers() const {
      return count_.load(std::memory_order_acquire) != 0;
    }

   private:
    std::atomic<size_t> count_{0};
  };

  void Run(JobDelegate* delegate, base::EnumSet<CodeFlushMode> code_flush_mode,
           unsigned mark_compact_epoch, bool should_keep_ages_unchanged);
  size_t GetMaxConcurrency(size_t worker_count);
  void Resume();

  std::unique_ptr<JobHandle> job_handle_;
  Heap* const heap_;
  MarkingWorklists* marking_worklists_;
  WeakObjects* const weak_objects_;
  std::vector<std::unique_ptr<TaskState>> task_state_;
  std::atomic<size_t> total_marked_bytes_{0};
  ActiveWorkers active_workers_;
  std::atomic<bool> another_ephemeron_iteration_{false};
  std::optional<uint64_t> current_job_trace_id_;

  friend class Heap;
};

}  // namespace internal
}  // namespace v8

#endif  // V8_HEAP_CONCURRENT_MARKING_H_
