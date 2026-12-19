// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <vector>

#include "include/v8-callbacks.h"
#include "include/v8-isolate.h"
#include "src/common/assert-scope.h"
#include "src/common/globals.h"
#include "src/execution/local-isolate.h"
#include "src/handles/handles-inl.h"
#include "src/handles/handles.h"
#include "src/handles/local-handles-inl.h"
#include "src/heap/heap-controller.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/local-factory-inl.h"
#include "src/heap/local-heap-inl.h"
#include "src/heap/parked-scope.h"
#include "src/objects/fixed-array.h"
#include "src/objects/hash-table-inl.h"
#include "src/objects/slots-inl.h"
#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {

using HeapAllocatorTest = TestWithIsolate;

namespace {
class LightRetryBackgroundThread final : public v8::base::Thread {
 public:
  explicit LightRetryBackgroundThread(Heap* heap)
      : v8::base::Thread(base::Thread::Options("LightRetryBackgroundThread")),
        heap_(heap) {}

  void Run() override {
    LocalHeap local_heap(heap_, ThreadKind::kBackground);
    UnparkedScope unparked_scope(&local_heap);
    Tagged<HeapObject> result =
        local_heap.AllocateRawWith<HeapAllocator::kLightRetry>(
            kMaxRegularHeapObjectSize * 2, AllocationType::kOld);
    CHECK(result.is_null());
  }

 private:
  Heap* heap_;
};
}  // namespace

TEST_F(HeapAllocatorTest, BackgroundLightRetryAtHeapLimit) {
  Isolate* i_isolate = this->i_isolate();
  Heap* heap = i_isolate->heap();
  v8::Isolate::Scope isolate_scope(this->v8_isolate());

  const size_t initial_max_old_generation_size =
      heap->limits()->max_old_generation_size();
  heap->limits()->SetMaximumSize(0);
  CHECK(!heap->CanExpandOldGeneration(0));

  i_isolate->main_thread_local_isolate()->ExecuteMainThreadWhileParked(
      [heap, initial_max_old_generation_size]() {
        LightRetryBackgroundThread thread(heap);
        CHECK(thread.Start());
        thread.Join();
        heap->limits()->SetMaximumSize(initial_max_old_generation_size);
      });
}

TEST_F(HeapAllocatorTest, TryResizeLargeObject) {
  if (!COMPRESS_POINTERS_BOOL) return;
  Isolate* i_isolate = this->i_isolate();
  HeapAllocator* allocator = i_isolate->main_thread_local_heap()->allocator();
  v8::Isolate::Scope isolate_scope(this->v8_isolate());
  HandleScope scope(i_isolate);
  constexpr uint32_t kInitialElements = 64 * KB;
  constexpr uint32_t kResizedElements = 2 * kInitialElements;
  Handle<FixedArray> array = i_isolate->factory()->NewFixedArray(
      kInitialElements, AllocationType::kYoung, AllocationHint().WithMayGrow());
  ReadOnlyRoots roots{i_isolate};

  for (uint32_t i = kInitialElements; i < kResizedElements; i++) {
    CHECK(allocator->TryResizeLargeObject(
        *array, FixedArray::SizeFor(static_cast<int>(i)),
        FixedArray::SizeFor(static_cast<int>(i + 1))));
    array->set_capacity(i + 1);
    MemsetTagged((*array)->RawFieldOfElementAt(i), roots.undefined_value(), 1);

    if (i % 20'000 == 0) {
      InvokeMinorGC();
    }
  }

  CHECK_EQ(roots.undefined_value(), array->get(0));
  CHECK_EQ(roots.undefined_value(), array->get(kInitialElements - 1));
  CHECK_EQ(roots.undefined_value(), array->get(kInitialElements));
  CHECK_EQ(roots.undefined_value(), array->get(kResizedElements - 1));

  InvokeMajorGC();
}

TEST_F(HeapAllocatorTest, CollectGarbageWithRetryForwardsGCCallbackFlags) {
  Isolate* i_isolate = this->i_isolate();
  Heap* heap = i_isolate->heap();
  v8::Isolate* isolate = this->v8_isolate();
  v8::Isolate::Scope isolate_scope(isolate);

  std::vector<v8::GCCallbackFlags> prologue_flags;
  std::vector<v8::GCCallbackFlags> epilogue_flags;
  auto record_flags = [](v8::Isolate*, v8::GCType, v8::GCCallbackFlags flags,
                         void* data) {
    static_cast<std::vector<v8::GCCallbackFlags>*>(data)->push_back(flags);
  };
  isolate->AddGCPrologueCallback(record_flags, &prologue_flags);
  isolate->AddGCEpilogueCallback(record_flags, &epilogue_flags);

  const GCCallbackFlags expected_flags = static_cast<GCCallbackFlags>(
      kGCCallbackFlagSynchronousPhantomCallbackProcessing |
      kGCCallbackFlagCollectAllExternalMemory);
  heap->CollectGarbageWithRetry(heap->main_thread_local_heap(), OLD_SPACE,
                                GarbageCollectionReason::kTesting,
                                expected_flags);

  isolate->RemoveGCPrologueCallback(record_flags, &prologue_flags);
  isolate->RemoveGCEpilogueCallback(record_flags, &epilogue_flags);

  ASSERT_EQ(1u, prologue_flags.size());
  EXPECT_EQ(expected_flags, prologue_flags[0]);
  ASSERT_EQ(1u, epilogue_flags.size());
  EXPECT_EQ(expected_flags, epilogue_flags[0]);
}

namespace {
class BackgroundHashTableEnsureCapacityThread final : public v8::base::Thread {
 public:
  explicit BackgroundHashTableEnsureCapacityThread(Isolate* isolate)
      : v8::base::Thread(
            base::Thread::Options("BackgroundHashTableEnsureCapacityThread")),
        isolate_(isolate) {}

  void Run() override {
    LocalIsolate local_isolate(isolate_, ThreadKind::kBackground);
    UnparkedScope unparked_scope(local_isolate.heap());
    LocalHandleScope handle_scope(local_isolate.heap());

    // Allocate a small table (capacity <= kMinCapacityForOldGrowth) and grow it
    // with the default AllocationType (kYoung), both into large and regular
    // object sizes. LocalIsolate growth must always stay in old space.
    Handle<NameToIndexHashTable> small_table =
        NameToIndexHashTable::New(&local_isolate, 1, AllocationType::kOld);
    CHECK_LE(
        small_table->Capacity(),
        static_cast<uint32_t>(NameToIndexHashTable::kMinCapacityForOldGrowth));

    // Growing past kMaxRegularHeapObjectSize on a background LocalIsolate must
    // allocate in LO_SPACE rather than NEW_LO_SPACE.
    Handle<NameToIndexHashTable> large_grown =
        NameToIndexHashTable::EnsureCapacity(&local_isolate, small_table,
                                             12000);
    CHECK(!HeapLayout::InYoungGeneration(*large_grown));
    CHECK_GT(large_grown->Size(), kMaxRegularHeapObjectSize);

    Handle<NameToIndexHashTable> regular_grown =
        NameToIndexHashTable::EnsureCapacity(&local_isolate, small_table, 16);
    CHECK(!HeapLayout::InYoungGeneration(*regular_grown));
  }

 private:
  Isolate* isolate_;
};
}  // namespace

TEST_F(HeapAllocatorTest, BackgroundHashTableEnsureCapacityUsesOldSpace) {
  Isolate* i_isolate = this->i_isolate();
  v8::Isolate::Scope isolate_scope(this->v8_isolate());

  i_isolate->main_thread_local_isolate()->ExecuteMainThreadWhileParked(
      [i_isolate]() {
        BackgroundHashTableEnsureCapacityThread thread(i_isolate);
        CHECK(thread.Start());
        thread.Join();
      });
}

}  // namespace internal
}  // namespace v8
