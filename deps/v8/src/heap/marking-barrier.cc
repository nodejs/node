// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/marking-barrier.h"

#include <memory>

#include "src/base/logging.h"
#include "src/common/globals.h"
#include "src/heap/heap-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/heap-write-barrier.h"
#include "src/heap/heap.h"
#include "src/heap/incremental-marking.h"
#include "src/heap/local-heap.h"
#include "src/heap/mark-compact-inl.h"
#include "src/heap/mark-compact.h"
#include "src/heap/marking-barrier-inl.h"
#include "src/heap/marking-worklist-inl.h"
#include "src/heap/marking-worklist.h"
#include "src/heap/mutable-page.h"
#include "src/heap/safepoint.h"
#include "src/objects/descriptor-array.h"
#include "src/objects/heap-object.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/objects-inl.h"

namespace v8 {
namespace internal {

MarkingBarrier::MarkingBarrier(LocalHeap* local_heap)
    : heap_(local_heap->heap()),
      is_main_thread_barrier_(local_heap->is_main_thread()),
      uses_shared_heap_(isolate()->has_shared_space()),
      is_shared_space_isolate_(isolate()->is_shared_space_isolate()) {}

MarkingBarrier::~MarkingBarrier() { DCHECK(typed_slots_map_.empty()); }

void MarkingBarrier::Write(Isolate* isolate, Tagged<HeapObject> host,
                           TrustedPointerSlot slot) {
#ifdef V8_ENABLE_SANDBOX
  DCHECK_EQ(isolate, this->isolate());
  DCHECK(IsCurrentMarkingBarrier());
  DCHECK(is_activated() || is_shared());

  // An indirect pointer slot can only contain a Smi if it is uninitialized (in
  // which case the vaue will be Smi::zero()). However, at this point the slot
  // must have been initialized because it was just written to.
  // During deserialization, the referenced object may not yet have been
  // published. We can still mark it here.
  Tagged<HeapObject> value =
      Cast<HeapObject>(slot.Relaxed_Load_AllowUnpublished(isolate));

  // If the host is in shared space, the target must be in the shared trusted
  // space. No other edges indirect pointers are currently possible in shared
  // space.
  DCHECK_IMPLIES(TrustedHeapLayout::InWritableSharedSpace(isolate, host),
                 MemoryChunk::FromHeapObject(value)
                         ->Metadata(isolate)
                         ->owner()
                         ->identity() == SHARED_TRUSTED_SPACE);

  if (HeapLayout::InReadOnlySpace(value)) return;

  DCHECK(!HeapLayout::InYoungGeneration(value));

  if (V8_UNLIKELY(uses_shared_heap_) && !is_shared_space_isolate_) {
    if (TrustedHeapLayout::InWritableSharedSpace(isolate, value)) {
      if (!is_shared()) return;
      // References to the shared trusted space may only originate from the
      // shared space.
      CHECK(TrustedHeapLayout::InWritableSharedSpace(isolate, host));
      DCHECK(
          MemoryChunk::FromHeapObject(value)->Metadata(isolate)->is_trusted());
      if (!TrustedHeapLayout::InBlackAllocatedPage(value)) {
        MarkValueShared(value);
      }
    } else {
      DCHECK(is_activated());
      MarkValueLocal(value);
    }
  } else {
    DCHECK(is_activated());
    MarkValueLocal(value);
  }

  // We don't need to record a slot here because the entries in the pointer
  // tables are not compacted and because the pointers stored in the table
  // entries are updated after compacting GC.
  static_assert(!TrustedPointerTable::kSupportsCompaction);
#else
  UNREACHABLE();
#endif
}

void MarkingBarrier::WriteWithoutHost(Tagged<HeapObject> value) {
  DCHECK(is_main_thread_barrier_);
  DCHECK(is_activated());

  // Without a shared heap and on the shared space isolate (= main isolate) all
  // objects are considered local.
  if (V8_UNLIKELY(uses_shared_heap_) && !is_shared_space_isolate_) {
    // On client isolates (= worker isolates) shared values can be ignored.
    if (HeapLayout::InWritableSharedSpace(value)) {
      return;
    }
  }
  if (HeapLayout::InReadOnlySpace(value)) return;
  MarkValueLocal(value);
}

void MarkingBarrier::Write(Tagged<InstructionStream> host,
                           RelocInfo* reloc_info, Tagged<HeapObject> value) {
  DCHECK(IsCurrentMarkingBarrier());
  DCHECK(!HeapLayout::InWritableSharedSpace(host));
  DCHECK(is_activated());
  DCHECK(WriteBarrier::IsMarking(isolate(), host));

  MarkValue(host, value);

  if (is_compacting_) {
    DCHECK(is_activated());
    if (is_main_thread_barrier_) {
      // An optimization to avoid allocating additional typed slots for the
      // main thread.
      MarkCompactCollector::RecordRelocSlot(host, reloc_info, value);
    } else {
      RecordRelocSlot(host, reloc_info, value);
    }
  }
}

void MarkingBarrier::Write(Tagged<JSArrayBuffer> host,
                           ArrayBufferExtension* extension) {
  DCHECK(IsCurrentMarkingBarrier());
  DCHECK(!HeapLayout::InWritableSharedSpace(host));
  DCHECK(is_activated());

  extension->Mark();
}

void MarkingBarrier::RecordRelocSlot(Tagged<InstructionStream> host,
                                     RelocInfo* rinfo,
                                     Tagged<HeapObject> target) {
  DCHECK(IsCurrentMarkingBarrier());
  if (!MarkCompactCollector::ShouldRecordRelocSlot(host, rinfo, target)) return;

  MarkCompactCollector::RecordRelocSlotInfo info =
      MarkCompactCollector::ProcessRelocInfo(host, rinfo, target);

  auto& typed_slots = typed_slots_map_[info.page_metadata];
  if (!typed_slots) {
    typed_slots.reset(new TypedSlots());
  }
  typed_slots->Insert(info.slot_type, info.offset);
}

namespace {
template <typename Space>
void SetGenerationPageFlags(Space* space, bool is_marking) {
  if constexpr (std::is_same_v<Space, OldSpace> ||
                std::is_same_v<Space, SharedSpace> ||
                std::is_same_v<Space, SharedTrustedSpace> ||
                std::is_same_v<Space, TrustedSpace> ||
                std::is_same_v<Space, CodeSpace>) {
    for (auto* p : *space) {
      p->SetOldGenerationPageFlags(is_marking);
    }
  } else if constexpr (std::is_same_v<Space, OldLargeObjectSpace> ||
                       std::is_same_v<Space, SharedLargeObjectSpace> ||
                       std::is_same_v<Space, SharedTrustedLargeObjectSpace> ||
                       std::is_same_v<Space, TrustedLargeObjectSpace> ||
                       std::is_same_v<Space, CodeLargeObjectSpace>) {
    for (auto* p : *space) {
      DCHECK(p->is_large());
      p->SetOldGenerationPageFlags(is_marking);
    }
  } else if constexpr (std::is_same_v<Space, NewSpace>) {
    for (auto* p : *space) {
      p->SetYoungGenerationPageFlags(is_marking);
    }
  } else {
    static_assert(std::is_same_v<Space, NewLargeObjectSpace>);
    for (auto* p : *space) {
      DCHECK(p->is_large());
      p->SetYoungGenerationPageFlags(is_marking);
    }
  }
}

void SetSpacesMarkingFlag(Heap* heap, bool is_marking) {
  SetGenerationPageFlags(heap->old_space(), is_marking);
  SetGenerationPageFlags(heap->lo_space(), is_marking);
  if (heap->new_space()) {
    SetGenerationPageFlags(heap->new_space(), is_marking);
  }
  SetGenerationPageFlags(heap->new_lo_space(), is_marking);
  {
    RwxMemoryWriteScope scope("For writing flags.");
    SetGenerationPageFlags(heap->code_space(), is_marking);
    SetGenerationPageFlags(heap->code_lo_space(), is_marking);
  }

  if (heap->shared_space()) {
    SetGenerationPageFlags(heap->shared_space(), is_marking);
  }
  if (heap->shared_lo_space()) {
    SetGenerationPageFlags(heap->shared_lo_space(), is_marking);
  }
  if (heap->shared_trusted_space()) {
    SetGenerationPageFlags(heap->shared_trusted_space(), is_marking);
  }
  if (heap->shared_trusted_lo_space()) {
    SetGenerationPageFlags(heap->shared_trusted_lo_space(), is_marking);
  }

  SetGenerationPageFlags(heap->trusted_space(), is_marking);
  SetGenerationPageFlags(heap->trusted_lo_space(), is_marking);
}
}  // namespace

// static
void MarkingBarrier::ActivateAll(Heap* heap, bool is_compacting) {
  SetSpacesMarkingFlag(heap, /*is_marking=*/true);

  heap->safepoint()->IterateLocalHeaps([is_compacting](LocalHeap* local_heap) {
    local_heap->marking_barrier()->Activate(is_compacting);
  });

  if (heap->isolate()->is_shared_space_isolate()) {
    heap->SetIsSharedMarkingFlag(true);
    heap->isolate()->global_safepoint()->IterateClientIsolates(
        [](Isolate* client) {
          // Force the RecordWrite builtin into the incremental marking code
          // path.
          client->heap()->SetIsSharedMarkingFlag(true);
          client->heap()->safepoint()->IterateLocalHeaps(
              [](LocalHeap* local_heap) {
                local_heap->marking_barrier()->ActivateShared();
              });
        });
  }
}

void MarkingBarrier::Activate(bool is_compacting) {
  DCHECK(!is_activated());
  is_compacting_ = is_compacting;
  worklists_.emplace(heap_->mark_compact_collector()->marking_worklists());
}

void MarkingBarrier::ActivateShared() {
  DCHECK(!is_shared());
  Isolate* shared_isolate = isolate()->shared_space_isolate();
  shared_heap_worklists_.emplace(
      shared_isolate->heap()->mark_compact_collector()->marking_worklists());
}

// static
void MarkingBarrier::DeactivateAll(Heap* heap) {
  SetSpacesMarkingFlag(heap, /*is_marking=*/false);

  heap->safepoint()->IterateLocalHeaps([](LocalHeap* local_heap) {
    local_heap->marking_barrier()->Deactivate();
  });

  if (heap->isolate()->is_shared_space_isolate()) {
    heap->SetIsSharedMarkingFlag(false);
    heap->isolate()->global_safepoint()->IterateClientIsolates(
        [](Isolate* client) {
          client->heap()->SetIsSharedMarkingFlag(false);
          client->heap()->safepoint()->IterateLocalHeaps(
              [](LocalHeap* local_heap) {
                local_heap->marking_barrier()->DeactivateShared();
              });
        });
  }
}

void MarkingBarrier::Deactivate() {
  DCHECK(is_activated());
  is_compacting_ = false;
  DCHECK(typed_slots_map_.empty());
  DCHECK(worklists_->IsEmpty());
  worklists_.reset();
}

void MarkingBarrier::DeactivateShared() {
  DCHECK(shared_heap_worklists_->IsEmpty());
  shared_heap_worklists_.reset();
}

// static
void MarkingBarrier::PublishAll(Heap* heap) {
  heap->safepoint()->IterateLocalHeaps([](LocalHeap* local_heap) {
    local_heap->marking_barrier()->PublishIfNeeded();
  });

  if (heap->isolate()->is_shared_space_isolate()) {
    heap->isolate()->global_safepoint()->IterateClientIsolates(
        [](Isolate* client) {
          client->heap()->safepoint()->IterateLocalHeaps(
              [](LocalHeap* local_heap) {
                local_heap->marking_barrier()->PublishSharedIfNeeded();
              });
        });
  }
}

void MarkingBarrier::PublishIfNeeded() {
  if (is_activated()) {
    worklists_->Publish();
    for (auto& it : typed_slots_map_) {
      MutablePage* memory_chunk = it.first;
      // Access to TypeSlots need to be protected, since LocalHeaps might
      // publish code in the background thread.
      base::MutexGuard guard(memory_chunk->mutex());
      std::unique_ptr<TypedSlots>& typed_slots = it.second;
      RememberedSet<OLD_TO_OLD>::MergeTyped(memory_chunk,
                                            std::move(typed_slots));
    }
    typed_slots_map_.clear();
  }
}

void MarkingBarrier::PublishSharedIfNeeded() {
  if (shared_heap_worklists_) {
    shared_heap_worklists_->Publish();
  }
}

bool MarkingBarrier::IsCurrentMarkingBarrier() {
  return LocalHeap::Current()->marking_barrier() == this;
}

Isolate* MarkingBarrier::isolate() const { return heap_->isolate(); }

#if DEBUG
void MarkingBarrier::AssertMarkingIsActivated() const {
  DCHECK(is_activated());
}

void MarkingBarrier::AssertSharedMarkingIsActivated() const {
  DCHECK(is_shared());
}
#endif  // DEBUG

#if V8_VERIFY_WRITE_BARRIERS
bool MarkingBarrier::IsMarked(const Tagged<HeapObject> value) const {
  return MarkingState(heap_->isolate()).IsMarked(value);
}
#endif  // V8_VERIFY_WRITE_BARRIERS

}  // namespace internal
}  // namespace v8
