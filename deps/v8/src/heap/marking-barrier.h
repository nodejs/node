// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_MARKING_BARRIER_H_
#define V8_HEAP_MARKING_BARRIER_H_

#include <optional>

#include "include/v8-internal.h"
#include "src/base/hashing.h"
#include "src/base/logging.h"
#include "src/common/globals.h"
#include "src/heap/mark-compact.h"
#include "src/heap/marking-worklist.h"
#include "src/heap/mutable-page.h"

namespace v8 {
namespace internal {

class Heap;
class LocalHeap;

class MarkingBarrier {
 public:
  explicit MarkingBarrier(LocalHeap*);
  ~MarkingBarrier();

  void Activate(bool is_compacting);
  void Deactivate();
  void PublishIfNeeded();

  void ActivateShared();
  void DeactivateShared();
  void PublishSharedIfNeeded();

  static void ActivateAll(Heap* heap, bool is_compacting);
  static void DeactivateAll(Heap* heap);
  V8_EXPORT_PRIVATE static void PublishAll(Heap* heap);

  template <typename TSlot, RecordYoungSlot kRecordYoung = RecordYoungSlot::kNo>
  void Write(Tagged<HeapObject> host, TSlot slot, Tagged<HeapObject> value);
  void Write(Isolate* isolate, Tagged<HeapObject> host,
             TrustedPointerSlot slot);
  void Write(Tagged<InstructionStream> host, RelocInfo*,
             Tagged<HeapObject> value);
  void Write(Tagged<JSArrayBuffer> host, ArrayBufferExtension*);
  // Only usable when there's no valid JS host object for this write, e.g., when
  // value is held alive from a global handle.
  void WriteWithoutHost(Tagged<HeapObject> value);

  inline void MarkValue(Tagged<HeapObject> host, Tagged<HeapObject> value);

  bool is_activated() const { return worklists_.has_value(); }

  // True for client isolates iff incremental marking is enabled on the main
  // isolate.
  bool is_shared() const { return shared_heap_worklists_.has_value(); }

  Heap* heap() const { return heap_; }

#if DEBUG
  void AssertMarkingIsActivated() const;
  void AssertSharedMarkingIsActivated() const;
#endif  // DEBUG

#if V8_VERIFY_WRITE_BARRIERS
  bool IsMarked(const Tagged<HeapObject> value) const;
#endif  // V8_VERIFY_WRITE_BARRIERS

 private:
  inline void MarkValueShared(Tagged<HeapObject> value);
  inline void MarkValueLocal(Tagged<HeapObject> value);

  void RecordRelocSlot(Tagged<InstructionStream> host, RelocInfo* rinfo,
                       Tagged<HeapObject> target);

  bool IsCurrentMarkingBarrier();

  template <typename TSlot>
  inline void MarkRange(Tagged<HeapObject> value, TSlot start, TSlot end);

  inline bool IsCompacting(Tagged<HeapObject> object) const;

  Isolate* isolate() const;

  Heap* heap_;
  std::optional<MarkingWorklists::Local> worklists_;
  std::optional<MarkingWorklists::Local> shared_heap_worklists_;
  std::unordered_map<MutablePage*, std::unique_ptr<TypedSlots>,
                     base::hash<MutablePage*>>
      typed_slots_map_;
  bool is_compacting_ = false;
  const bool is_main_thread_barrier_;
  const bool uses_shared_heap_;
  const bool is_shared_space_isolate_;
};

}  // namespace internal
}  // namespace v8

#endif  // V8_HEAP_MARKING_BARRIER_H_
