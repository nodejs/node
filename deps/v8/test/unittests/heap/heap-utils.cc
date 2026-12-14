// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "test/unittests/heap/heap-utils.h"

#include <algorithm>

#include "src/base/iterator.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/heap/cppgc-js/cpp-heap.h"
#include "src/heap/factory.h"
#include "src/heap/gc-tracer-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/incremental-marking.h"
#include "src/heap/main-allocator-inl.h"
#include "src/heap/mark-compact.h"
#include "src/heap/marking-barrier.h"
#include "src/heap/memory-reducer.h"
#include "src/heap/new-spaces.h"
#include "src/heap/normal-page-inl.h"
#include "src/heap/safepoint.h"
#include "src/heap/spaces-inl.h"
#include "src/objects/free-space-inl.h"

namespace v8 {
namespace internal {

void HeapInternalsBase::SetForceOOM(Heap* heap, bool value) {
  heap->set_force_oom(value);
}

void HeapInternalsBase::SetForceGCOnNextAllocation(Heap* heap, bool value) {
  heap->set_force_gc_on_next_allocation(value);
}

void HeapInternalsBase::SetDelaySweeperTasksForTesting(Heap* heap, bool value) {
  heap->delay_sweeper_tasks_for_testing_ = value;
}

int HeapInternalsBase::MemoryReducerStateId(Heap* heap) {
  return reinterpret_cast<MemoryReducer*>(heap->memory_reducer())->state_.id();
}

MinorGCJob* HeapInternalsBase::minor_gc_job(Heap* heap) {
  return heap->minor_gc_job();
}

size_t HeapInternalsBase::OldGenerationSpaceAvailable(Heap* heap) {
  return heap->OldGenerationSpaceAvailable();
}

bool HeapInternalsBase::InvokeNearHeapLimitCallback(Heap* heap) {
  return heap->InvokeNearHeapLimitCallback();
}

void HeapInternalsBase::SimulateIncrementalMarking(Heap* heap,
                                                   bool force_completion) {
  static constexpr auto kStepSize = v8::base::TimeDelta::FromMilliseconds(100);
  CHECK(v8_flags.incremental_marking);
  IncrementalMarking* marking = heap->incremental_marking();

  if (heap->sweeping_in_progress()) {
    SafepointScope scope(heap->isolate(),
                         kGlobalSafepointForSharedSpaceIsolate);
    heap->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  }

  if (marking->IsStopped()) {
    heap->StartIncrementalMarking(GCFlag::kNoFlags,
                                  GarbageCollectionReason::kTesting);
  }
  CHECK(marking->IsMarking());
  if (!force_completion) return;

  SafepointScope scope(heap->isolate(), kGlobalSafepointForSharedSpaceIsolate);
  MarkingBarrier::PublishAll(heap);
  marking->MarkRootsForTesting();

  while (!marking->IsMarkingComplete()) {
    marking->AdvanceForTesting(kStepSize);
  }
}

int FixedArrayLenFromSize(int size) {
  return std::min({(size - OFFSET_OF_DATA_START(FixedArray)) / kTaggedSize,
                   FixedArray::kMaxRegularLength});
}

void HeapInternalsBase::SimulateFullSpace(
    NewSpace* new_space, std::vector<Handle<FixedArray>>* out_handles) {
  Heap* heap = new_space->heap();
  SafepointScope safepoint_scope(heap->isolate(),
                                 kGlobalSafepointForSharedSpaceIsolate);
  heap->FreeLinearAllocationAreas();
  // If you see this check failing, disable the flag at the start of your test:
  // v8_flags.stress_concurrent_allocation.Set(false);
  // Background thread allocating concurrently interferes with this function.
  CHECK(!v8_flags.stress_concurrent_allocation);
  new_space->heap()->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);
  NewSpace* space = heap->new_space();
  do {
    FillCurrentPage(space, out_handles);
  } while (space->AddFreshPage());
}

void HeapInternalsBase::SimulateFullSpace(PagedSpace* space) {
  Heap* heap = space->heap();
  SafepointScope safepoint_scope(heap->isolate(),
                                 kGlobalSafepointForSharedSpaceIsolate);
  heap->FreeLinearAllocationAreas();
  // If you see this check failing, disable the flag at the start of your test:
  // v8_flags.stress_concurrent_allocation.Set(false);
  // Background thread allocating concurrently interferes with this function.
  CHECK(!v8_flags.stress_concurrent_allocation);
  heap->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);
  space->ResetFreeList();
}

namespace {

std::vector<Handle<FixedArray>> CreatePadding(
    Heap* heap, int padding_size, AllocationType allocation,
    int object_size = kMaxRegularHeapObjectSize) {
  std::vector<Handle<FixedArray>> handles;
  Isolate* isolate = heap->isolate();
  int allocate_memory;
  int length;
  int free_memory = padding_size;
  heap->FreeMainThreadLinearAllocationAreas();
  if (allocation == AllocationType::kOld) {
    int overall_free_memory = static_cast<int>(heap->old_space()->Available());
    CHECK(padding_size <= overall_free_memory || overall_free_memory == 0);
  } else {
    int overall_free_memory = static_cast<int>(heap->new_space()->Available());
    CHECK(padding_size <= overall_free_memory || overall_free_memory == 0);
  }
  while (free_memory > 0) {
    if (free_memory > object_size) {
      allocate_memory = object_size;
      length = FixedArrayLenFromSize(allocate_memory);
    } else {
      allocate_memory = free_memory;
      length = FixedArrayLenFromSize(allocate_memory);
      if (length <= 0) {
        // Not enough room to create another FixedArray, so create a filler.
        if (allocation == AllocationType::kOld) {
          LinearAllocationArea* old_space =
              &heap->isolate()->isolate_data()->old_allocation_info();
          heap->CreateFillerObjectAt(old_space->top(), free_memory);
        } else {
          LinearAllocationArea* new_space =
              &heap->isolate()->isolate_data()->new_allocation_info();
          heap->CreateFillerObjectAt(new_space->top(), free_memory);
        }
        break;
      }
    }
    handles.push_back(isolate->factory()->NewFixedArray(length, allocation));
    CHECK((allocation == AllocationType::kYoung &&
           heap->new_space()->Contains(*handles.back())) ||
          (allocation == AllocationType::kOld &&
           heap->InOldSpace(*handles.back())) ||
          v8_flags.single_generation);
    free_memory -= handles.back()->Size();
  }
  heap->FreeMainThreadLinearAllocationAreas();
  return handles;
}

void FillCurrentSemiSpacePageButNBytes(
    NewSpace* space, int extra_bytes,
    std::vector<Handle<FixedArray>>* out_handles = nullptr) {
  // We cannot rely on `space->limit()` to point to the end of the current page
  // in the case where inline allocations are disabled, it actually points to
  // the current allocation pointer.
  DCHECK_IMPLIES(
      !space->heap()->IsInlineAllocationEnabled(),
      space->heap()->NewSpaceTop() == space->heap()->NewSpaceLimit());

  int space_remaining = space->GetSpaceRemainingOnCurrentPageForTesting();
  CHECK_GE(space_remaining, extra_bytes);
  int new_linear_size = space_remaining - extra_bytes;
  if (new_linear_size == 0) return;
  std::vector<Handle<FixedArray>> handles =
      CreatePadding(space->heap(), new_linear_size, AllocationType::kYoung);
  if (out_handles != nullptr) {
    out_handles->insert(out_handles->end(), handles.begin(), handles.end());
  }
}

void FillCurrentSemiSpacePage(NewSpace* space,
                              std::vector<Handle<FixedArray>>* out_handles) {
  FillCurrentSemiSpacePageButNBytes(space, 0, out_handles);
}

}  // namespace

std::vector<Handle<FixedArray>> HeapInternalsBase::CreatePadding(
    Heap* heap, int padding_size, AllocationType allocation, int object_size) {
  return internal::CreatePadding(heap, padding_size, allocation, object_size);
}

void HeapInternalsBase::FillCurrentPage(
    NewSpace* space, std::vector<Handle<FixedArray>>* out_handles) {
  space->heap()->FreeMainThreadLinearAllocationAreas();
  PauseAllocationObserversScope pause_observers(space->heap());
  FillCurrentSemiSpacePage(space, out_handles);
  space->heap()->FreeMainThreadLinearAllocationAreas();
}

void HeapInternalsBase::FillCurrentPageButNBytes(
    NewSpace* space, int extra_bytes,
    std::vector<Handle<FixedArray>>* out_handles) {
  space->heap()->FreeMainThreadLinearAllocationAreas();
  PauseAllocationObserversScope pause_observers(space->heap());
  FillCurrentSemiSpacePageButNBytes(space, extra_bytes, out_handles);
  space->heap()->FreeMainThreadLinearAllocationAreas();
}

bool IsNewObjectInCorrectGeneration(Tagged<HeapObject> object) {
  return v8_flags.single_generation ? !HeapLayout::InYoungGeneration(object)
                                    : HeapLayout::InYoungGeneration(object);
}

ManualGCScope::ManualGCScope(Isolate* isolate)
    : isolate_(isolate),
      flag_concurrent_marking_(v8_flags.concurrent_marking),
      flag_concurrent_sweeping_(v8_flags.concurrent_sweeping),
      flag_stress_concurrent_allocation_(v8_flags.stress_concurrent_allocation),
      flag_stress_incremental_marking_(v8_flags.stress_incremental_marking),
      flag_parallel_marking_(v8_flags.parallel_marking),
      flag_detect_ineffective_gcs_near_heap_limit_(
          v8_flags.detect_ineffective_gcs_near_heap_limit),
      flag_cppheap_concurrent_marking_(v8_flags.cppheap_concurrent_marking) {
  // Some tests run threaded (back-to-back) and thus the GC may already be
  // running by the time a ManualGCScope is created. Finalizing existing marking
  // prevents any undefined/unexpected behavior.
  if (isolate) {
    auto* heap = isolate->heap();
    if (heap->incremental_marking()->IsMarking()) {
      InvokeAtomicMajorGC(isolate);
    }
  }

  v8_flags.concurrent_marking.Set(false);
  v8_flags.concurrent_sweeping.Set(false);
  v8_flags.stress_incremental_marking.Set(false);
  v8_flags.stress_concurrent_allocation.Set(false);
  // Parallel marking has a dependency on concurrent marking.
  v8_flags.parallel_marking.Set(false);
  v8_flags.detect_ineffective_gcs_near_heap_limit.Set(false);
  // CppHeap concurrent marking has a dependency on concurrent marking.
  v8_flags.cppheap_concurrent_marking.Set(false);

  if (isolate_) {
    isolate_->heap()->cpp_heap()->UpdateGCCapabilitiesFromFlagsForTesting();
  }
}

ManualGCScope::~ManualGCScope() {
  v8_flags.concurrent_marking.Set(flag_concurrent_marking_);
  v8_flags.concurrent_sweeping.Set(flag_concurrent_sweeping_);
  v8_flags.stress_concurrent_allocation.Set(flag_stress_concurrent_allocation_);
  v8_flags.stress_incremental_marking.Set(flag_stress_incremental_marking_);
  v8_flags.parallel_marking.Set(flag_parallel_marking_);
  v8_flags.detect_ineffective_gcs_near_heap_limit.Set(
      flag_detect_ineffective_gcs_near_heap_limit_);
  v8_flags.cppheap_concurrent_marking.Set(flag_cppheap_concurrent_marking_);

  if (isolate_) {
    isolate_->heap()->cpp_heap()->UpdateGCCapabilitiesFromFlagsForTesting();
  }
}

void AbandonCurrentlyFreeMemory(PagedSpace* space) {
  Heap* heap = space->heap();
  SafepointScope safepoint_scope(heap->isolate(),
                                 kGlobalSafepointForSharedSpaceIsolate);
  heap->FreeLinearAllocationAreas();

  for (NormalPage* page : *space) {
    page->MarkNeverAllocateForTesting();
  }
}

Tagged<HeapObject> AllocateAligned(Heap* heap, MainAllocator* allocator,
                                   int size, AllocationAlignment alignment) {
  AllocationResult allocation = allocator->AllocateRawForceAlignmentForTesting(
      size, alignment, AllocationOrigin::kRuntime);
  Tagged<HeapObject> obj;
  allocation.To(&obj);
  heap->CreateFillerObjectAt(obj.address(), size);
  return obj;
}

Address AlignOldSpace(Heap* heap, AllocationAlignment alignment, int offset) {
  LinearAllocationArea* old_space =
      &heap->isolate()->isolate_data()->old_allocation_info();
  int fill = MainAllocator::GetFillToAlign(old_space->top(), alignment);
  int allocation = fill + offset;
  if (allocation) {
    AllocateAligned(heap, heap->allocator()->old_space_allocator(), allocation,
                    kTaggedAligned);
  }
  Address top = old_space->top();
  // Now force the remaining allocation onto the free list.
  heap->FreeMainThreadLinearAllocationAreas();
  return top;
}

void ForceEvacuationCandidate(NormalPage* page) {
  Isolate* isolate = page->owner()->heap()->isolate();
  SafepointScope safepoint(isolate, kGlobalSafepointForSharedSpaceIsolate);
  CHECK(v8_flags.manual_evacuation_candidates_selection);
  page->set_forced_evacuation_candidate_for_testing(true);
  page->owner()->heap()->FreeLinearAllocationAreas();
}

AllocationResult HeapInternalsBase::AllocateRawForTest(
    Heap* heap, int size_in_bytes, AllocationType type,
    AllocationOrigin origin) {
  return heap->AllocateRaw(size_in_bytes, type, origin);
}

// This is the same as Factory::NewByteArray, except it doesn't retry on
// allocation failure.
AllocationResult HeapInternalsBase::AllocateByteArrayForTest(
    Heap* heap, uint32_t length, AllocationType allocation_type) {
  DCHECK_LE(length, ByteArray::kMaxLength);
  int size = ByteArray::SizeFor(length);
  Tagged<HeapObject> result;
  {
    AllocationResult allocation = heap->AllocateRaw(size, allocation_type);
    if (!allocation.To(&result)) return allocation;
  }

  result->set_map_after_allocation(heap->isolate(),
                                   ReadOnlyRoots(heap).byte_array_map(),
                                   SKIP_WRITE_BARRIER);
  Cast<ByteArray>(result)->set_length(length);
  return AllocationResult::FromObject(result);
}

AllocationResult HeapInternalsBase::AllocateFixedArrayForTest(
    Heap* heap, uint32_t length, AllocationType allocation) {
  DCHECK_LE(length, FixedArray::kMaxLength);
  int size = FixedArray::SizeFor(length);
  Tagged<HeapObject> obj;
  {
    AllocationResult result = heap->AllocateRaw(size, allocation);
    if (!result.To(&obj)) return result;
  }
  obj->set_map_after_allocation(heap->isolate(),
                                ReadOnlyRoots(heap).fixed_array_map(),
                                SKIP_WRITE_BARRIER);
  Tagged<FixedArray> array = Cast<FixedArray>(obj);
  array->set_length(length);
  MemsetTagged(array->RawFieldOfFirstElement(),
               ReadOnlyRoots(heap).undefined_value(), length);
  return AllocationResult::FromObject(array);
}

// This is the same as Factory::NewContextfulMapForCurrentContext, except it
// doesn't retry on allocation failure.
AllocationResult HeapInternalsBase::AllocateMapForTest(Isolate* isolate) {
  Heap* heap = isolate->heap();
  Tagged<HeapObject> obj;
  AllocationResult alloc = heap->AllocateRaw(Map::kSize, AllocationType::kMap);
  if (!alloc.To(&obj)) return alloc;
  ReadOnlyRoots roots(isolate);
  obj->set_map_after_allocation(isolate, *isolate->meta_map());
  return AllocationResult::FromObject(isolate->factory()->InitializeMap(
      Cast<Map>(obj), JS_OBJECT_TYPE, JSObject::kHeaderSize,
      TERMINAL_FAST_ELEMENTS_KIND, 0, roots));
}

}  // namespace internal
}  // namespace v8
