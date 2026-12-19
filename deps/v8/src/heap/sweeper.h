// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_SWEEPER_H_
#define V8_HEAP_SWEEPER_H_

#include <limits>
#include <map>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/base/platform/condition-variable.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/heap/gc-tracer.h"
#include "src/heap/memory-allocator.h"
#include "src/heap/slot-set.h"
#include "src/tasks/cancelable-task.h"

namespace v8 {
namespace internal {

class MutablePage;
class NonAtomicMarkingState;
class NormalPage;
class LargePage;
class PagedSpace;
class Space;

enum class FreeSpaceTreatmentMode { kIgnoreFreeSpace, kZapFreeSpace };

class Sweeper {
 public:
  using SweepingList = std::vector<NormalPage*>;
  using SweptList = std::vector<NormalPage*>;

  enum class SweepingMode { kEagerDuringGC, kLazyOrConcurrent };

  explicit Sweeper(Heap* heap);
  ~Sweeper();

  bool sweeping_in_progress() const { return sweeping_in_progress_; }

  void TearDown();

  void AddPage(AllocationSpace space, NormalPage* page);

  // Returns true if any swept pages can be allocated on.
  bool ParallelSweepSpace(
      AllocationSpace identity, SweepingMode sweeping_mode, bool is_main_thread,
      uint32_t max_pages = std::numeric_limits<uint32_t>::max());

  void EnsurePageIsSwept(NormalPage* page);
  void WaitForPageToBeSwept(NormalPage* page);

  // After calling this function sweeping is considered to be in progress
  // and the main thread can sweep lazily, but the background sweeper tasks
  // are not running yet.
  void StartSweeping();
  void InitializeSweeping();
  V8_EXPORT_PRIVATE void StartSweeperTasks();

  // Finishes all sweeping tasks/work without changing the sweeping state.
  void FinishJobs();
  // Finishes all sweeping tasks/work and resets sweeping state to NOT in
  // progress.
  void EnsureCompleted();

  bool AreSweeperTasksRunning() const;

  bool UsingSweeperTasks() const;

  NormalPage* GetSweptPageSafe(PagedSpace* space);
  SweptList GetAllSweptPagesSafe(PagedSpace* space);

  bool IsSweepingDoneForSpace(AllocationSpace space) const;

  GCTracer::Scope::ScopeId GetTracingScope(bool is_joining_thread);

  bool ShouldRefillFreelistForSpace(AllocationSpace space) const;

  uint64_t GetTraceIdForFlowEvent() const;

#if DEBUG
  // Can only be called on the main thread when no tasks are running.
  bool HasUnsweptPages() const;
#endif  // DEBUG

  // Computes OS page boundaries for unused memory.
  V8_EXPORT_PRIVATE static std::optional<base::AddressRegion>
  ComputeDiscardMemoryArea(Address start, Address end);

 private:
  NonAtomicMarkingState* marking_state() const { return marking_state_; }

  void ParallelSweepPage(NormalPage* page, AllocationSpace identity,
                         SweepingMode sweeping_mode, bool is_main_thread);

  void RawSweep(NormalPage* p, FreeSpaceTreatmentMode free_space_treatment_mode,
                SweepingMode sweeping_mode, bool should_reduce_memory,
                bool is_main_thread);

  void ZeroOrDiscardUnusedMemory(NormalPage* page, Address addr, size_t size);

  class ConcurrentSweeper;
  class SweeperJob;

  static constexpr int kNumberOfSweepingSpaces =
      LAST_SWEEPABLE_SPACE - FIRST_SWEEPABLE_SPACE + 1;

  template <typename Callback>
  void ForAllSweepingSpaces(Callback callback) const {
    callback(OLD_SPACE);
    callback(CODE_SPACE);
    callback(SHARED_SPACE);
    callback(TRUSTED_SPACE);
    callback(SHARED_TRUSTED_SPACE);
  }

  // Helper function for RawSweep. Depending on the FreeListRebuildingMode and
  // FreeSpaceTreatmentMode this function may add the free memory to a free
  // list, make the memory iterable, clear it, and return the free memory to
  // the operating system.
  size_t FreeAndProcessFreedMemory(
      Address free_start, Address free_end, NormalPage* page, Space* space,
      FreeSpaceTreatmentMode free_space_treatment_mode,
      bool should_reduce_memory);

  // Helper function for RawSweep. Handle remembered set entries in the freed
  // memory which require clearing.
  void CleanupRememberedSetEntriesForFreedMemory(
      Address free_start, Address free_end, NormalPage* page,
      bool record_free_ranges, TypedSlotSet::FreeRangesMap* free_ranges_map,
      SweepingMode sweeping_mode);

  // Helper function for RawSweep. Clears invalid typed slots in the given free
  // ranges.
  void CleanupTypedSlotsInFreeMemory(
      NormalPage* page, const TypedSlotSet::FreeRangesMap& free_ranges_map,
      SweepingMode sweeping_mode);

  // Helper function for RawSweep. Clears the mark bits and ensures consistency
  // of live bytes.
  void ClearMarkBitsAndHandleLivenessStatistics(NormalPage* page,
                                                size_t live_bytes);

  size_t ConcurrentSweepingPageCount();

  NormalPage* GetSweepingPageSafe(AllocationSpace space);
  bool TryRemoveSweepingPageSafe(AllocationSpace space, NormalPage* page);

  void PrepareToBeSweptPage(AllocationSpace space, NormalPage* page);

  static bool IsValidSweepingSpace(AllocationSpace space) {
    return space >= FIRST_SWEEPABLE_SPACE && space <= LAST_SWEEPABLE_SPACE;
  }

  static int GetSweepSpaceIndex(AllocationSpace space) {
    DCHECK(IsValidSweepingSpace(space));
    return space - FIRST_SWEEPABLE_SPACE;
  }

  void AddSweptPage(NormalPage* page, AllocationSpace identity);

  Heap* const heap_;
  NonAtomicMarkingState* const marking_state_;
  base::Mutex mutex_;
  base::ConditionVariable cv_page_swept_;
  SweptList swept_list_[kNumberOfSweepingSpaces];
  SweepingList sweeping_list_[kNumberOfSweepingSpaces];
  std::atomic<bool> has_sweeping_work_[kNumberOfSweepingSpaces]{false};
  std::atomic<bool> has_swept_pages_[kNumberOfSweepingSpaces]{false};
  // Main thread can finalize sweeping, while background threads allocation
  // slow path checks this flag to see whether it could support concurrent
  // sweeping.
  std::atomic<bool> sweeping_in_progress_{false};
  std::unique_ptr<JobHandle> job_handle_;
  std::vector<ConcurrentSweeper> concurrent_sweepers_;
  uint64_t trace_id_ = 0;
  uint64_t background_trace_id_ = 0;
  bool should_reduce_memory_ = false;
};

}  // namespace internal
}  // namespace v8

#endif  // V8_HEAP_SWEEPER_H_
