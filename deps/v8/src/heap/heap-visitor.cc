// Copyright 2011 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/heap-visitor.h"

#include "src/execution/isolate-utils-inl.h"
#include "src/heap/heap-inl.h"
#include "src/heap/heap-visitor-inl.h"
#include "src/heap/mark-compact-inl.h"
#include "src/objects/allocation-site.h"
#include "src/objects/casting-inl.h"
#include "src/objects/heap-object-field-inl.h"
#include "src/objects/js-weak-refs.h"

namespace v8 {
namespace internal {

void FatalVisitorFallthrough(Tagged<HeapObject> object, Tagged<Map> map,
                             VisitorId visitor_id) {
  // Add some debugging information before crashing.
  Isolate* isolate;
  if (GetIsolateFromHeapObject(object, &isolate)) {
    isolate->PushParamsAndDie(
        "unknown visitor id in heap object iteration",
        reinterpret_cast<void*>(object.ptr()),
        reinterpret_cast<void*>(map.ptr()),
        reinterpret_cast<void*>(static_cast<intptr_t>(visitor_id)));
  }
  UNREACHABLE();
}

std::pair<Tagged<Map>, size_t> ReloadJSObjectMapAndSizeConcurrent(
    Tagged<HeapObject> object, VisitorId visitor_id) {
  while (true) {
    Tagged<Map> map = object->map(kAcquireLoad);
    DCHECK_EQ(map->visitor_id(), visitor_id);
    if (std::optional<int> raw_size =
            JSObject::TryReadSizeFromMapConcurrently(object, map)) [[likely]] {
      DCHECK_NE(*raw_size, kVariableSizeSentinel);
      return {map, static_cast<uint32_t>(*raw_size)};
    }
  }
}

template <class T>
struct WeakListVisitor;

template <class T>
Tagged<Object> VisitWeakList(Heap* heap, Tagged<Object> list,
                             WeakObjectRetainer* retainer) {
  static constexpr int kSlotOffset = WeakListVisitor<T>::kWeakNextOffset;

  Tagged<HeapObject> undefined = ReadOnlyRoots(heap).undefined_value();
  Tagged<Object> head = undefined;
  Tagged<T> tail;
  const bool should_record_slots = retainer->ShouldRecordSlots();

  while (list != undefined) {
    // Check whether to keep the candidate in the list.
    Tagged<Object> retained = retainer->RetainAs(list);

    // Move to the next element before the WeakNext is cleared.
    list = Cast<HeapObject>(list)->RawField(kSlotOffset).load();

    if (retained != Tagged<Object>()) {
      if (head == undefined) {
        // First element in the list.
        head = retained;
      } else {
        // Subsequent elements in the list.
        DCHECK(!tail.is_null());
        Tagged<HeapObject> slot_holder = Cast<HeapObject>(tail);
        ObjectSlot slot = slot_holder->RawField(kSlotOffset);
        // Any needed write barriers are handled by
        // `WeakObjectRetainer::RecordSlot`.
        slot.store(retained);
        if (should_record_slots) {
          retainer->RecordSlot(slot_holder, slot, Cast<HeapObject>(retained));
        }
      }
      // Retained object is new tail.
      DCHECK(!IsUndefined(retained));
      tail = Cast<T>(retained);

      // tail is a live object, visit it.
      WeakListVisitor<T>::VisitLiveObject(heap, tail);
    }
  }

  // Terminate the list if there is one or more elements.
  if (!tail.is_null()) {
    Cast<HeapObject>(tail)->RawField(kSlotOffset).store(undefined);
  }
  return head;
}

template <>
struct WeakListVisitor<Context> {
  static constexpr int kWeakNextOffset =
      FixedArray::SizeFor(Context::NEXT_CONTEXT_LINK);

  static void VisitLiveObject(Heap* heap, Tagged<Context> context) {
    DCHECK_EQ(Heap::MARK_COMPACT, heap->gc_state());
    // Record the slots of the weak entries in the native context.
    for (int idx = Context::FIRST_WEAK_SLOT;
         idx < Context::NATIVE_CONTEXT_SLOTS; ++idx) {
      ObjectSlot slot(&context->elements()[idx]);
      MarkCompactCollector::RecordSlot(context, slot, Cast<HeapObject>(*slot));
    }
  }
};

template <>
struct WeakListVisitor<JSFinalizationRegistry> {
  static constexpr int kWeakNextOffset =
      offsetof(JSFinalizationRegistry, next_dirty_);

  static void VisitLiveObject(Heap* heap, Tagged<JSFinalizationRegistry> obj) {
    heap->set_dirty_js_finalization_registries_list_tail(obj);
  }
};

template Tagged<Object> VisitWeakList<Context>(Heap* heap, Tagged<Object> list,
                                               WeakObjectRetainer* retainer);

template Tagged<Object> VisitWeakList<JSFinalizationRegistry>(
    Heap* heap, Tagged<Object> list, WeakObjectRetainer* retainer);
}  // namespace internal
}  // namespace v8
