// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/mutable-page.h"

#include <new>

#include "src/base/logging.h"
#include "src/base/platform/mutex.h"
#include "src/base/platform/platform.h"
#include "src/common/code-memory-access-inl.h"
#include "src/common/globals.h"
#include "src/heap/base-page.h"
#include "src/heap/incremental-marking.h"
#include "src/heap/marking-state-inl.h"
#include "src/heap/memory-allocator.h"
#include "src/heap/memory-chunk-layout.h"
#include "src/heap/mutable-page-inl.h"
#include "src/heap/spaces.h"
#include "src/objects/heap-object.h"

namespace v8::internal {

MutablePage::MutablePage(Heap* heap, BaseSpace* space, size_t chunk_size,
                         Address area_start, Address area_end,
                         VirtualMemory reservation, PageSize page_size,
                         Executability executability)
    : BasePage(heap, space, chunk_size, area_start, area_end,
               std::move(reservation), executability) {
  DCHECK_NE(space->identity(), RO_SPACE);

  if (page_size == PageSize::kRegular) {
    active_system_pages_ = std::make_unique<ActiveSystemPages>();
    active_system_pages_->Init(
        sizeof(MemoryChunk), MemoryAllocator::GetCommitPageSizeBits(), size());
  }

  // TODO(sroettger): The following fields are accessed most often (AFAICT) and
  // are moved to the end to occupy the same cache line as the slot set array.
  // Without this change, there was a 0.5% performance impact after cache line
  // aligning the metadata on x64 (before, the metadata started at offset 0x10).
  // After reordering, the impact is still 0.1%/0.2% on jetstream2/speedometer3,
  // so there should be some more optimization potential here.
  static constexpr auto kOffsetOfFirstFastField = offsetof(MutablePage, heap_);
  static constexpr auto kOffsetOfLastFastField =
      offsetof(MutablePage, slot_set_) +
      sizeof(SlotSet*) * RememberedSetType::OLD_TO_NEW;
  // The fast fields can span multiple blocks for interference sizes below 64.
  // Even when the check passes, the metadata object's allocation does not
  // guarantee cache-line alignment.
  static constexpr size_t kInterferenceSize =
      std::hardware_destructive_interference_size;
  static_assert(kInterferenceSize < 64 ||
                kOffsetOfFirstFastField / kInterferenceSize ==
                    kOffsetOfLastFastField / kInterferenceSize);
}

// static
MemoryChunk::MainThreadFlags MutablePage::OldGenerationPageFlags(
    MarkingMode marking_mode, AllocationSpace space) {
  MemoryChunk::MainThreadFlags flags_to_set = MemoryChunk::NO_FLAGS;

#if V8_ENABLE_STICKY_MARK_BITS_BOOL
  if constexpr (v8_flags.sticky_mark_bits.value()) {
    if (space != OLD_SPACE) {
      flags_to_set |= MemoryChunk::STICKY_MARK_BIT_CONTAINS_ONLY_OLD;
    }
  }
#endif  // V8_ENABLE_STICKY_MARK_BITS_BOOL

  if (marking_mode == MarkingMode::kMajorMarking) {
    flags_to_set |= MemoryChunk::POINTERS_TO_HERE_ARE_INTERESTING |
                    MemoryChunk::POINTERS_FROM_HERE_ARE_INTERESTING |
                    MemoryChunk::INCREMENTAL_MARKING;
#if V8_ENABLE_STICKY_MARK_BITS_BOOL
    flags_to_set |= MemoryChunk::STICKY_MARK_BIT_IS_MAJOR_GC_IN_PROGRESS;
#endif
  } else if (IsAnyWritableSharedSpace(space)) {
    // We need to track pointers into the SHARED_SPACE for OLD_TO_SHARED.
    flags_to_set |= MemoryChunk::POINTERS_TO_HERE_ARE_INTERESTING;
  } else {
    flags_to_set |= MemoryChunk::POINTERS_FROM_HERE_ARE_INTERESTING;
    if (marking_mode == MarkingMode::kMinorMarking) {
      flags_to_set |= MemoryChunk::INCREMENTAL_MARKING;
    }
  }

  return flags_to_set;
}

// static
MemoryChunk::MainThreadFlags MutablePage::YoungGenerationPageFlags(
    MarkingMode marking_mode) {
  MemoryChunk::MainThreadFlags flags =
      MemoryChunk::POINTERS_TO_HERE_ARE_INTERESTING;
  if (marking_mode != MarkingMode::kNoMarking) {
    flags |= MemoryChunk::POINTERS_FROM_HERE_ARE_INTERESTING;
    flags |= MemoryChunk::INCREMENTAL_MARKING;
#if V8_ENABLE_STICKY_MARK_BITS_BOOL
    if (marking_mode == MarkingMode::kMajorMarking) {
      flags |= MemoryChunk::STICKY_MARK_BIT_IS_MAJOR_GC_IN_PROGRESS;
    }
#endif
  }
  return flags;
}

MemoryChunk::MainThreadFlags MutablePage::ComputeInitialFlags(
    Executability executable) const {
  const AllocationSpace space = owner()->identity();
  MemoryChunk::MainThreadFlags flags = MemoryChunk::NO_FLAGS;

  if (IsAnyNewSpace(space)) {
    flags |=
        YoungGenerationPageFlags(heap()->incremental_marking()->marking_mode());
  } else {
    flags |= OldGenerationPageFlags(
        heap()->incremental_marking()->marking_mode(), space);
    if (!IsAnyLargeSpace(space) &&
        heap()->incremental_marking()->black_allocation() &&
        v8_flags.black_allocated_pages) {
      // Disable the write barrier for objects pointing to this page. We don't
      // need to trigger the barrier for pointers to old black-allocated pages,
      // since those are never considered for evacuation. However, we have to
      // keep the old->shared remembered set across multiple GCs, so those
      // pointers still need to be recorded.
      if (!IsAnyWritableSharedSpace(space)) {
        flags &= ~MemoryChunk::POINTERS_TO_HERE_ARE_INTERESTING;
      }
      // And mark the page as black allocated.
      flags |= MemoryChunk::BLACK_ALLOCATED;
    }
  }

  // All pages of a shared heap need to be marked with this flag.
  if (IsAnyWritableSharedSpace(space)) {
    flags |= MemoryChunk::IN_WRITABLE_SHARED_SPACE;
  }

  return flags;
}

void MutablePage::SetOldGenerationPageFlags(MarkingMode marking_mode) {
  const auto owner = owner_identity();
  MemoryChunk::MainThreadFlags flags_to_set =
      OldGenerationPageFlags(marking_mode, owner);
  MemoryChunk::MainThreadFlags flags_to_clear = MemoryChunk::NO_FLAGS;

  if (marking_mode != MarkingMode::kMajorMarking) {
    if (IsAnyWritableSharedSpace(owner)) {
      // No need to track OLD_TO_NEW or OLD_TO_SHARED within the shared space.
      flags_to_clear |= MemoryChunk::POINTERS_FROM_HERE_ARE_INTERESTING |
                        MemoryChunk::INCREMENTAL_MARKING;
    } else {
      flags_to_clear |= MemoryChunk::POINTERS_TO_HERE_ARE_INTERESTING;
      if (marking_mode != MarkingMode::kMinorMarking) {
        flags_to_clear |= MemoryChunk::INCREMENTAL_MARKING;
      }
    }
  }

  SetFlagsNonExecutable(flags_to_set, flags_to_set);
  ClearFlagsNonExecutable(flags_to_clear);
}

void MutablePage::SetYoungGenerationPageFlags(MarkingMode marking_mode) {
  const MemoryChunk::MainThreadFlags flags_to_set =
      YoungGenerationPageFlags(marking_mode);
  MemoryChunk::MainThreadFlags flags_to_clear = MemoryChunk::NO_FLAGS;
  if (marking_mode == MarkingMode::kNoMarking) {
    flags_to_clear |= MemoryChunk::POINTERS_FROM_HERE_ARE_INTERESTING;
    flags_to_clear |= MemoryChunk::INCREMENTAL_MARKING;
  }

  SetFlagsNonExecutable(flags_to_set, flags_to_set);
  ClearFlagsNonExecutable(flags_to_clear);
}

size_t MutablePage::CommittedPhysicalMemory() const {
  if (!base::OS::HasLazyCommits() || is_large()) return size();
  return active_system_pages_->Size(MemoryAllocator::GetCommitPageSizeBits());
}

void MutablePage::ReleaseAllocatedMemoryNeededForWritableChunk() {
  DCHECK(SweepingDone());

  active_system_pages_.reset();

  possibly_empty_buckets_.Release();
  ReleaseSlotSet(OLD_TO_NEW);
  ReleaseSlotSet(OLD_TO_NEW_BACKGROUND);
  ReleaseSlotSet(OLD_TO_OLD);
  ReleaseSlotSet(TRUSTED_TO_CODE);
  ReleaseSlotSet(OLD_TO_SHARED);
  ReleaseSlotSet(TRUSTED_TO_TRUSTED);
  ReleaseSlotSet(TRUSTED_TO_SHARED_TRUSTED);
  ReleaseSlotSet(SURVIVOR_TO_EXTERNAL_POINTER);
  ReleaseTypedSlotSet(OLD_TO_NEW);
  ReleaseTypedSlotSet(OLD_TO_OLD);
  ReleaseTypedSlotSet(OLD_TO_SHARED);

  if (!is_large()) {
    NormalPage* page = static_cast<NormalPage*>(this);
    page->ReleaseFreeListCategories();
  }
}

void MutablePage::ReleaseAllAllocatedMemory() {
  ReleaseAllocatedMemoryNeededForWritableChunk();
}

SlotSet* MutablePage::AllocateSlotSet(RememberedSetType type) {
  SlotSet* new_slot_set = SlotSet::Allocate(BucketsInSlotSet());
  SlotSet* old_slot_set = base::AsAtomicPointer::AcquireRelease_CompareAndSwap(
      &slot_set_[type], nullptr, new_slot_set);
  if (old_slot_set) {
    SlotSet::Delete(new_slot_set);
    new_slot_set = old_slot_set;
  }
  DCHECK_NOT_NULL(new_slot_set);
  return new_slot_set;
}

void MutablePage::ReleaseSlotSet(RememberedSetType type) {
  SlotSet* slot_set = slot_set_[type];
  if (slot_set) {
    slot_set_[type] = nullptr;
    SlotSet::Delete(slot_set);
  }
}

TypedSlotSet* MutablePage::AllocateTypedSlotSet(RememberedSetType type) {
  TypedSlotSet* typed_slot_set = new TypedSlotSet(ChunkAddress());
  TypedSlotSet* old_value = base::AsAtomicPointer::Release_CompareAndSwap(
      &typed_slot_set_[type], nullptr, typed_slot_set);
  if (old_value) {
    delete typed_slot_set;
    typed_slot_set = old_value;
  }
  DCHECK(typed_slot_set);
  return typed_slot_set;
}

void MutablePage::ReleaseTypedSlotSet(RememberedSetType type) {
  TypedSlotSet* typed_slot_set = typed_slot_set_[type];
  if (typed_slot_set) {
    typed_slot_set_[type] = nullptr;
    delete typed_slot_set;
  }
}

bool MutablePage::ContainsAnySlots() const {
  for (int rs_type = 0; rs_type < NUMBER_OF_REMEMBERED_SET_TYPES; rs_type++) {
    if (slot_set_[rs_type] || typed_slot_set_[rs_type]) {
      return true;
    }
  }
  return false;
}

int MutablePage::ComputeFreeListsLength() {
  int length = 0;
  for (int cat = kFirstCategory; cat <= owner()->free_list()->last_category();
       cat++) {
    if (categories_[cat] != nullptr) {
      length += categories_[cat]->FreeListLength();
    }
  }
  return length;
}

bool MutablePage::IsLivenessClear() const {
  CHECK_IMPLIES(marking_bitmap()->IsClean(), live_bytes() == 0);
  return marking_bitmap()->IsClean();
}

void MutablePage::SetFlagMaybeExecutable(MemoryChunk::Flag flag) {
  if (is_executable()) {
    RwxMemoryWriteScope scope("Set a MemoryChunk flag in executable memory.");
    SetFlagUnlocked(flag);
  } else {
    SetFlagUnlocked(flag);
  }
}

void MutablePage::ClearFlagMaybeExecutable(MemoryChunk::Flag flag) {
  if (is_executable()) {
    RwxMemoryWriteScope scope("Set a MemoryChunk flag in executable memory.");
    ClearFlagUnlocked(flag);
  } else {
    ClearFlagUnlocked(flag);
  }
}

void MutablePage::MarkNeverEvacuate() { set_never_evacuate(); }

}  // namespace v8::internal
