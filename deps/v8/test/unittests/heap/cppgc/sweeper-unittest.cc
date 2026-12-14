// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/cppgc-internal/sweeper.h"

#include <algorithm>

#include "include/cppgc/allocation.h"
#include "include/cppgc/cross-thread-persistent.h"
#include "include/cppgc/persistent.h"
#include "src/base/page-allocator.h"
#include "src/heap/cppgc-internal/globals.h"
#include "src/heap/cppgc-internal/heap-object-header.h"
#include "src/heap/cppgc-internal/heap-page.h"
#include "src/heap/cppgc-internal/heap-visitor.h"
#include "src/heap/cppgc-internal/heap.h"
#include "src/heap/cppgc-internal/memory.h"
#include "src/heap/cppgc-internal/object-view.h"
#include "src/heap/cppgc-internal/page-memory.h"
#include "src/heap/cppgc-internal/stats-collector.h"
#include "test/unittests/heap/cppgc/tests.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace cppgc {
namespace internal {

namespace {

size_t g_destructor_callcount;

template <size_t Size>
class GCed : public GarbageCollected<GCed<Size>> {
 public:
  virtual ~GCed() { ++g_destructor_callcount; }

  virtual void Trace(cppgc::Visitor*) const {}

 private:
  char array[Size];
};

class SweeperTest : public testing::TestWithHeap {
 public:
  SweeperTest() { g_destructor_callcount = 0; }

  void Sweep() {
    Heap* heap = Heap::From(GetHeap());
    ResetLinearAllocationBuffers();
    Sweeper& sweeper = heap->sweeper();
    // Pretend do finish marking as StatsCollector verifies that Notify*
    // methods are called in the right order.
    heap->stats_collector()->NotifyMarkingStarted(
        CollectionType::kMajor, GCConfig::MarkingType::kAtomic,
        GCConfig::IsForcedGC::kNotForced);
    heap->stats_collector()->NotifyMarkingCompleted(0);
    const SweepingConfig sweeping_config{
        SweepingConfig::SweepingType::kAtomic,
        SweepingConfig::CompactableSpaceHandling::kSweep};
    sweeper.Start(sweeping_config);
    sweeper.FinishIfRunning();
  }

  void MarkObject(void* payload) {
    HeapObjectHeader& header = HeapObjectHeader::FromObject(payload);
    header.TryMarkAtomic();
    BasePage* page = BasePage::FromPayload(&header);
    page->IncrementMarkedBytes(page->is_large()
                                   ? LargePage::From(page)->PayloadSize()
                                   : header.AllocatedSize());
  }

  PageBackend* GetBackend() { return Heap::From(GetHeap())->page_backend(); }
};

}  // namespace

TEST_F(SweeperTest, SweepUnmarkedNormalObject) {
  constexpr size_t kObjectSize = 8;
  using Type = GCed<kObjectSize>;

  MakeGarbageCollected<Type>(GetAllocationHandle());

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(1u, g_destructor_callcount);
}

TEST_F(SweeperTest, DontSweepMarkedNormalObject) {
  constexpr size_t kObjectSize = 8;
  using Type = GCed<kObjectSize>;

  auto* object = MakeGarbageCollected<Type>(GetAllocationHandle());
  MarkObject(object);
  BasePage* page = BasePage::FromPayload(object);
  BaseSpace& space = page->space();

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(0u, g_destructor_callcount);
  // Check that page is returned back to the space.
  EXPECT_NE(space.end(), std::find(space.begin(), space.end(), page));
  EXPECT_NE(nullptr, GetBackend()->Lookup(reinterpret_cast<Address>(object)));
}

TEST_F(SweeperTest, SweepUnmarkedLargeObject) {
  constexpr size_t kObjectSize = kLargeObjectSizeThreshold * 2;
  using Type = GCed<kObjectSize>;

  auto* object = MakeGarbageCollected<Type>(GetAllocationHandle());
  BasePage* page = BasePage::FromPayload(object);
  BaseSpace& space = page->space();

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(1u, g_destructor_callcount);
  // Check that page is gone.
  EXPECT_EQ(space.end(), std::find(space.begin(), space.end(), page));
  EXPECT_EQ(nullptr, GetBackend()->Lookup(reinterpret_cast<Address>(object)));
}

TEST_F(SweeperTest, DontSweepMarkedLargeObject) {
  constexpr size_t kObjectSize = kLargeObjectSizeThreshold * 2;
  using Type = GCed<kObjectSize>;

  auto* object = MakeGarbageCollected<Type>(GetAllocationHandle());
  MarkObject(object);
  BasePage* page = BasePage::FromPayload(object);
  BaseSpace& space = page->space();

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(0u, g_destructor_callcount);
  // Check that page is returned back to the space.
  EXPECT_NE(space.end(), std::find(space.begin(), space.end(), page));
  EXPECT_NE(nullptr, GetBackend()->Lookup(reinterpret_cast<Address>(object)));
}

TEST_F(SweeperTest, SweepMultipleObjectsOnPage) {
  constexpr size_t kObjectSize = 8;
  using Type = GCed<kObjectSize>;
  const size_t kNumberOfObjects =
      NormalPage::PayloadSize() / (sizeof(Type) + sizeof(HeapObjectHeader));

  for (size_t i = 0; i < kNumberOfObjects; ++i) {
    MakeGarbageCollected<Type>(GetAllocationHandle());
  }

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(kNumberOfObjects, g_destructor_callcount);
}

TEST_F(SweeperTest, SweepObjectsOnAllArenas) {
  MakeGarbageCollected<GCed<1>>(GetAllocationHandle());
  MakeGarbageCollected<GCed<32>>(GetAllocationHandle());
  MakeGarbageCollected<GCed<64>>(GetAllocationHandle());
  MakeGarbageCollected<GCed<128>>(GetAllocationHandle());
  MakeGarbageCollected<GCed<2 * kLargeObjectSizeThreshold>>(
      GetAllocationHandle());

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(5u, g_destructor_callcount);
}

TEST_F(SweeperTest, SweepMultiplePagesInSingleSpace) {
  MakeGarbageCollected<GCed<2 * kLargeObjectSizeThreshold>>(
      GetAllocationHandle());
  MakeGarbageCollected<GCed<2 * kLargeObjectSizeThreshold>>(
      GetAllocationHandle());
  MakeGarbageCollected<GCed<2 * kLargeObjectSizeThreshold>>(
      GetAllocationHandle());

  EXPECT_EQ(0u, g_destructor_callcount);

  Sweep();

  EXPECT_EQ(3u, g_destructor_callcount);
}

TEST_F(SweeperTest, CoalesceFreeListEntries) {
  constexpr size_t kObjectSize = 32;
  using Type = GCed<kObjectSize>;

  auto* object1 = MakeGarbageCollected<Type>(GetAllocationHandle());
  auto* object2 = MakeGarbageCollected<Type>(GetAllocationHandle());
  auto* object3 = MakeGarbageCollected<Type>(GetAllocationHandle());
  auto* object4 = MakeGarbageCollected<Type>(GetAllocationHandle());

  MarkObject(object1);
  MarkObject(object4);

  Address object2_start =
      reinterpret_cast<Address>(&HeapObjectHeader::FromObject(object2));
  Address object3_end =
      reinterpret_cast<Address>(&HeapObjectHeader::FromObject(object3)) +
      HeapObjectHeader::FromObject(object3).AllocatedSize();

  const BasePage* page = BasePage::FromPayload(object2);
  const FreeList& freelist = NormalPageSpace::From(page->space()).free_list();

  const FreeList::Block coalesced_block = {
      object2_start, static_cast<size_t>(object3_end - object2_start)};

  EXPECT_EQ(0u, g_destructor_callcount);
  EXPECT_FALSE(freelist.ContainsForTesting(coalesced_block));

  Sweep();

  EXPECT_EQ(2u, g_destructor_callcount);
  EXPECT_TRUE(freelist.ContainsForTesting(coalesced_block));
}

namespace {

class GCInDestructor final : public GarbageCollected<GCInDestructor> {
 public:
  explicit GCInDestructor(Heap* heap) : heap_(heap) {}
  ~GCInDestructor() {
    // Instead of directly calling GC, allocations should be supported here as
    // well.
    heap_->CollectGarbage(internal::GCConfig::ConservativeAtomicConfig());
  }
  void Trace(Visitor*) const {}

 private:
  Heap* heap_;
};

}  // namespace

TEST_F(SweeperTest, SweepDoesNotTriggerRecursiveGC) {
  auto* internal_heap = internal::Heap::From(GetHeap());
  size_t saved_epoch = internal_heap->epoch();
  MakeGarbageCollected<GCInDestructor>(GetAllocationHandle(), internal_heap);
  PreciseGC();
  EXPECT_EQ(saved_epoch + 1, internal_heap->epoch());
}

TEST_F(SweeperTest, UnmarkObjects) {
  auto* normal_object = MakeGarbageCollected<GCed<32>>(GetAllocationHandle());
  auto* large_object =
      MakeGarbageCollected<GCed<kLargeObjectSizeThreshold * 2>>(
          GetAllocationHandle());

  auto& normal_object_header = HeapObjectHeader::FromObject(normal_object);
  auto& large_object_header = HeapObjectHeader::FromObject(large_object);

  MarkObject(normal_object);
  MarkObject(large_object);

  EXPECT_TRUE(normal_object_header.IsMarked());
  EXPECT_TRUE(large_object_header.IsMarked());

  Sweep();

  if (Heap::From(GetHeap())->generational_gc_supported()) {
    EXPECT_TRUE(normal_object_header.IsMarked());
    EXPECT_TRUE(large_object_header.IsMarked());
  } else {
    EXPECT_FALSE(normal_object_header.IsMarked());
    EXPECT_FALSE(large_object_header.IsMarked());
  }
}

TEST_F(SweeperTest, LazySweepingDuringAllocation) {
  // The test allocates objects in such a way that the object with its header is
  // power of two. This is to make sure that if there is some padding at the end
  // of the page, it will go to a different freelist bucket. To get that,
  // subtract vptr and object-header-size from a power-of-two.
  static constexpr size_t kGCObjectSize =
      256 - sizeof(void*) - sizeof(HeapObjectHeader);
  using GCedObject = GCed<kGCObjectSize>;
  static_assert(v8::base::bits::IsPowerOfTwo(sizeof(GCedObject) +
                                             sizeof(HeapObjectHeader)));

  static const size_t kObjectsPerPage =
      NormalPage::PayloadSize() /
      (sizeof(GCedObject) + sizeof(HeapObjectHeader));
  // This test expects each page contain at least 2 objects.
  DCHECK_LT(2u, kObjectsPerPage);
  PreciseGC();
  std::vector<Persistent<GCedObject>> first_page;
  first_page.push_back(MakeGarbageCollected<GCedObject>(GetAllocationHandle()));
  GCedObject* expected_address_on_first_page =
      MakeGarbageCollected<GCedObject>(GetAllocationHandle());
  for (size_t i = 2; i < kObjectsPerPage; ++i) {
    first_page.push_back(
        MakeGarbageCollected<GCedObject>(GetAllocationHandle()));
  }
  std::vector<Persistent<GCedObject>> second_page;
  second_page.push_back(
      MakeGarbageCollected<GCedObject>(GetAllocationHandle()));
  GCedObject* expected_address_on_second_page =
      MakeGarbageCollected<GCedObject>(GetAllocationHandle());
  for (size_t i = 2; i < kObjectsPerPage; ++i) {
    second_page.push_back(
        MakeGarbageCollected<GCedObject>(GetAllocationHandle()));
  }
  testing::TestPlatform::DisableBackgroundTasksScope no_concurrent_sweep_scope(
      GetPlatformHandle().get());
  g_destructor_callcount = 0;
  static constexpr GCConfig config = {
      CollectionType::kMajor, StackState::kNoHeapPointers,
      GCConfig::MarkingType::kAtomic,
      GCConfig::SweepingType::kIncrementalAndConcurrent};
  Heap::From(GetHeap())->CollectGarbage(config);
  // Incremental sweeping is active and the space should have two pages with
  // no room for an additional GCedObject. Allocating a new GCedObject should
  // trigger sweeping. All objects other than the 2nd object on each page are
  // marked. Lazy sweeping on allocation should reclaim the object on one of
  // the pages and reuse its memory. The object on the other page should remain
  // un-reclaimed. To confirm: the newly object will be allcoated at one of the
  // expected addresses and the GCedObject destructor is only called once.
  GCedObject* new_object1 =
      MakeGarbageCollected<GCedObject>(GetAllocationHandle());
  EXPECT_EQ(1u, g_destructor_callcount);
  EXPECT_TRUE((new_object1 == expected_address_on_first_page) ||
              (new_object1 == expected_address_on_second_page));
  // Allocating again should reclaim the other unmarked object and reuse its
  // memory. The destructor will be called again and the new object will be
  // allocated in one of the expected addresses but not the same one as before.
  GCedObject* new_object2 =
      MakeGarbageCollected<GCedObject>(GetAllocationHandle());
  EXPECT_EQ(2u, g_destructor_callcount);
  EXPECT_TRUE((new_object2 == expected_address_on_first_page) ||
              (new_object2 == expected_address_on_second_page));
  EXPECT_NE(new_object1, new_object2);
}

TEST_F(SweeperTest, LazySweepingNormalPages) {
  using GCedObject = GCed<sizeof(size_t)>;
  EXPECT_EQ(0u, g_destructor_callcount);
  PreciseGC();
  EXPECT_EQ(0u, g_destructor_callcount);
  MakeGarbageCollected<GCedObject>(GetAllocationHandle());
  static constexpr GCConfig config = {
      CollectionType::kMajor, StackState::kNoHeapPointers,
      GCConfig::MarkingType::kAtomic,
      // Sweeping type must not include concurrent as that could lead to the
      // concurrent sweeper holding onto pages in rare cases which delays
      // reclamation of objects.
      GCConfig::SweepingType::kIncremental};
  Heap::From(GetHeap())->CollectGarbage(config);
  EXPECT_EQ(0u, g_destructor_callcount);
  MakeGarbageCollected<GCedObject>(GetAllocationHandle());
  EXPECT_EQ(1u, g_destructor_callcount);
  PreciseGC();
  EXPECT_EQ(2u, g_destructor_callcount);
}

namespace {
class AllocatingFinalizer : public GarbageCollected<AllocatingFinalizer> {
 public:
  static size_t destructor_callcount_;
  explicit AllocatingFinalizer(AllocationHandle& allocation_handle)
      : allocation_handle_(allocation_handle) {}
  ~AllocatingFinalizer() {
    MakeGarbageCollected<GCed<sizeof(size_t)>>(allocation_handle_);
    ++destructor_callcount_;
  }
  void Trace(Visitor*) const {}

 private:
  AllocationHandle& allocation_handle_;
};
size_t AllocatingFinalizer::destructor_callcount_ = 0;
}  // namespace

TEST_F(SweeperTest, AllocationDuringFinalizationIsNotSwept) {
  AllocatingFinalizer::destructor_callcount_ = 0;
  g_destructor_callcount = 0;
  MakeGarbageCollected<AllocatingFinalizer>(GetAllocationHandle(),
                                            GetAllocationHandle());
  PreciseGC();
  EXPECT_LT(0u, AllocatingFinalizer::destructor_callcount_);
  EXPECT_EQ(0u, g_destructor_callcount);
}

TEST_F(SweeperTest, DiscardingNormalPageMemory) {
  if (!CanPurgeMemory()) return;
  Heap::From(GetHeap())->set_purge_memory_mode(PurgeMemoryMode::kDiscard);

  // Test ensures that free list payload is discarded and accounted for on page
  // level. The object is held by a Persistent as it needs to stay alive across
  // both GCs below; a raw pointer that is no longer used may not be found by
  // conservative stack scanning.
  Persistent<GCed<1>> holder =
      MakeGarbageCollected<GCed<1>>(GetAllocationHandle());
  ConservativeMemoryDiscardingGC();
  auto* page = NormalPage::From(BasePage::FromPayload(holder.Get()));
  // Assume the `holder` object is the first on the page for simplifying exact
  // discarded count.
  ASSERT_EQ(static_cast<void*>(page->PayloadStart() + sizeof(HeapObjectHeader)),
            holder.Get());
  // No other object on the page is live.
  Address free_list_payload_start =
      page->PayloadStart() +
      HeapObjectHeader::FromObject(holder.Get()).AllocatedSize() +
      sizeof(kFreeListEntrySize);
  uintptr_t start =
      RoundUp(reinterpret_cast<uintptr_t>(free_list_payload_start),
              GetPlatform().GetPageAllocator()->CommitPageSize());
  uintptr_t end = RoundDown(reinterpret_cast<uintptr_t>(page->PayloadEnd()),
                            GetPlatform().GetPageAllocator()->CommitPageSize());
  EXPECT_GT(end, start);
  EXPECT_EQ(page->purged_memory(), end - start);
  EXPECT_EQ(Heap::From(GetHeap())->stats_collector()->purged_memory_size(),
            end - start);

  // A repeated memory-reducing GC without new allocations keeps the same
  // purged memory size.
  ConservativeMemoryDiscardingGC();
  EXPECT_EQ(page->purged_memory(), end - start);
  EXPECT_EQ(Heap::From(GetHeap())->stats_collector()->purged_memory_size(),
            end - start);
}

TEST_F(SweeperTest, AllocationOnlyRestoresReusedSystemPages) {
  if (!CanPurgeMemory()) return;
  Heap* heap = Heap::From(GetHeap());
  heap->set_purge_memory_mode(PurgeMemoryMode::kDiscard);

  const size_t commit_page_size =
      GetPlatform().GetPageAllocator()->CommitPageSize();
  // The garbage object below needs to cover a full system page and still fit
  // on a normal page.
  if (commit_page_size > kLargeObjectSizeThreshold / 4) return;

  // Lay out a page as [first][garbage][second][unused], so that a
  // memory-reducing GC leaves two free blocks behind that both contain
  // purged system pages.
  using Object = GCed<256>;
  const auto garbage_additional_bytes =
      static_cast<uint32_t>(2 * commit_page_size);
  Persistent<Object> first =
      MakeGarbageCollected<Object>(GetAllocationHandle());
  MakeGarbageCollected<Object>(GetAllocationHandle(),
                               AdditionalBytes(garbage_additional_bytes));
  Persistent<Object> second =
      MakeGarbageCollected<Object>(GetAllocationHandle());
  auto* page = NormalPage::From(BasePage::FromPayload(first.Get()));
  ASSERT_EQ(page, BasePage::FromPayload(second.Get()));

  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kReleaseMemory});
  const size_t purged_memory_after_gc = page->purged_memory();
  EXPECT_GT(purged_memory_after_gc, 0u);
  EXPECT_EQ(purged_memory_after_gc,
            heap->stats_collector()->purged_memory_size());

  // The allocation is served from one of the two free blocks. Only the system
  // pages of that block are in use again.
  Persistent<Object> third =
      MakeGarbageCollected<Object>(GetAllocationHandle());
  ASSERT_EQ(page, BasePage::FromPayload(third.Get()));
  EXPECT_GT(page->purged_memory(), 0u);
  EXPECT_LT(page->purged_memory(), purged_memory_after_gc);
  EXPECT_EQ(page->purged_memory(),
            heap->stats_collector()->purged_memory_size());
}

TEST_F(SweeperTest, PurgeMemoryModeOffDoesNotPurgeNormalPageMemory) {
  Heap* heap = Heap::From(GetHeap());
  heap->set_purge_memory_mode(PurgeMemoryMode::kOff);

  Persistent<GCed<1>> holder =
      MakeGarbageCollected<GCed<1>>(GetAllocationHandle());
  ConservativeMemoryDiscardingGC();
  auto* page = NormalPage::From(BasePage::FromPayload(holder.Get()));
  EXPECT_EQ(0u, page->purged_memory());
  EXPECT_EQ(0u, heap->stats_collector()->purged_memory_size());
}

TEST_F(SweeperTest, DecommittedNormalPageMemoryIsRecommittedOnAllocation) {
  if (!CanPurgeMemory()) return;
  Heap* heap = Heap::From(GetHeap());
  heap->set_purge_memory_mode(PurgeMemoryMode::kDecommit);

  const size_t commit_page_size =
      GetPlatform().GetPageAllocator()->CommitPageSize();
  // The objects with additional bytes below need to cover a full system page
  // and still fit on a normal page.
  if (commit_page_size > kLargeObjectSizeThreshold / 4) return;

  // Lay out a page as [first][garbage][second][unused], so that a
  // memory-reducing GC leaves two free blocks behind that both contain
  // decommitted system pages.
  using Object = GCed<256>;
  const auto additional_bytes = static_cast<uint32_t>(2 * commit_page_size);
  Persistent<Object> first =
      MakeGarbageCollected<Object>(GetAllocationHandle());
  MakeGarbageCollected<Object>(GetAllocationHandle(),
                               AdditionalBytes(additional_bytes));
  Persistent<Object> second =
      MakeGarbageCollected<Object>(GetAllocationHandle());
  auto* page = NormalPage::From(BasePage::FromPayload(first.Get()));
  ASSERT_EQ(page, BasePage::FromPayload(second.Get()));

  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kReleaseMemory});
  const size_t decommitted_memory_after_gc = page->purged_memory();
  EXPECT_GT(decommitted_memory_after_gc, 0u);

  // The allocation is served from decommitted memory, which is inaccessible
  // until it is recommitted. Write to all system pages the object covers.
  Persistent<Object> third = MakeGarbageCollected<Object>(
      GetAllocationHandle(), AdditionalBytes(additional_bytes));
  ASSERT_EQ(page, BasePage::FromPayload(third.Get()));
  memset(static_cast<void*>(third.Get() + 1), 0xab, additional_bytes);
  EXPECT_GT(page->purged_memory(), 0u);
  EXPECT_LT(page->purged_memory(), decommitted_memory_after_gc);
  EXPECT_EQ(page->purged_memory(),
            heap->stats_collector()->purged_memory_size());
}

TEST_F(SweeperTest, EmptyPageWithDecommittedMemoryIsNotPooled) {
  if (!CanPurgeMemory()) return;
  Heap* heap = Heap::From(GetHeap());
  heap->set_purge_memory_mode(PurgeMemoryMode::kDecommit);

  Persistent<GCed<256>> holder =
      MakeGarbageCollected<GCed<256>>(GetAllocationHandle());
  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kReleaseMemory});
  auto* page = NormalPage::From(BasePage::FromPayload(holder.Get()));
  ASSERT_GT(page->purged_memory(), 0u);
  ASSERT_EQ(0u, GetBackend()->page_pool().pooled());

  // The page becomes empty in a GC that retains memory. Empty pages are
  // pooled, unless they have decommitted memory.
  holder.Clear();
  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kRetainMemory});
  EXPECT_EQ(0u, GetBackend()->page_pool().pooled());
  EXPECT_EQ(0u, heap->stats_collector()->purged_memory_size());
}

TEST_F(SweeperTest, ConservativeGCWithPointerIntoDecommittedMemory) {
  if (!CanPurgeMemory()) return;
  Heap* heap = Heap::From(GetHeap());
  heap->set_purge_memory_mode(PurgeMemoryMode::kDecommit);

  Persistent<GCed<32>> holder =
      MakeGarbageCollected<GCed<32>>(GetAllocationHandle());
  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kReleaseMemory});

  auto* page = NormalPage::From(BasePage::FromPayload(holder.Get()));
  ASSERT_GT(page->purged_memory(), 0u);
  const size_t commit_page_size =
      GetPlatform().GetPageAllocator()->CommitPageSize();
  const uintptr_t decommitted_end = RoundDown(
      reinterpret_cast<uintptr_t>(page->PayloadEnd()), commit_page_size);
  const uintptr_t decommitted_start = decommitted_end - page->purged_memory();

  // Keep a pointer into the decommitted region on the stack during a
  // conservative GC. Conservative stack scanning must not dereference it.
  const void* const expected_ptr =
      reinterpret_cast<const void*>(decommitted_start + commit_page_size / 2);
  const void* volatile decommitted_ptr = expected_ptr;
  ConservativeGC();
  EXPECT_EQ(expected_ptr, decommitted_ptr);
}

namespace {

class FailingDecommitPageAllocator final : public v8::base::PageAllocator {
 public:
  bool DecommitPages(void* address, size_t size) override {
    ++decommit_calls_;
    return false;
  }

  size_t decommit_calls() const { return decommit_calls_; }

 private:
  size_t decommit_calls_ = 0;
};

class FailingDecommitPlatform final : public testing::TestPlatform {
 public:
  PageAllocator* GetPageAllocator() override { return &page_allocator_; }
  FailingDecommitPageAllocator& failing_allocator() { return page_allocator_; }

 private:
  FailingDecommitPageAllocator page_allocator_;
};

V8_NOINLINE uint8_t ReadByte(volatile const uint8_t* ptr) { return *ptr; }

}  // namespace

TEST_F(SweeperTest, DecommitFailureKeepsMemoryResident) {
  if (!CanPurgeMemory()) return;
  auto platform = std::make_shared<FailingDecommitPlatform>();
  auto custom_heap = cppgc::Heap::Create(platform);
  Heap* heap = Heap::From(custom_heap.get());
  heap->set_purge_memory_mode(PurgeMemoryMode::kDecommit);

  Persistent<GCed<256>> holder =
      MakeGarbageCollected<GCed<256>>(custom_heap->GetAllocationHandle());
  auto* page = NormalPage::From(BasePage::FromPayload(holder.Get()));

  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kReleaseMemory});
  EXPECT_GT(platform->failing_allocator().decommit_calls(), 0u);
  EXPECT_EQ(0u, page->purged_memory());
  EXPECT_EQ(0u, heap->stats_collector()->purged_memory_size());
}

using SweeperDeathTest = SweeperTest;

TEST_F(SweeperDeathTest, DecommittedNormalPageMemoryIsInaccessible) {
  if (!CanPurgeMemory()) return;
  Heap* heap = Heap::From(GetHeap());
  heap->set_purge_memory_mode(PurgeMemoryMode::kDecommit);

  Persistent<GCed<256>> holder =
      MakeGarbageCollected<GCed<256>>(GetAllocationHandle());
  heap->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic,
                        GCConfig::FreeMemoryHandling::kReleaseMemory});

  auto* page = NormalPage::From(BasePage::FromPayload(holder.Get()));
  ASSERT_GT(page->purged_memory(), 0u);
  const size_t commit_page_size =
      GetPlatform().GetPageAllocator()->CommitPageSize();
  const uintptr_t decommitted_end = RoundDown(
      reinterpret_cast<uintptr_t>(page->PayloadEnd()), commit_page_size);
  const uintptr_t decommitted_start = decommitted_end - page->purged_memory();
  const auto* decommitted_byte =
      reinterpret_cast<volatile const uint8_t*>(decommitted_start);
  EXPECT_DEATH_IF_SUPPORTED(ReadByte(decommitted_byte), "");
}

namespace {

class Holder final : public GarbageCollected<Holder> {
 public:
  static size_t destructor_callcount;

  void Trace(Visitor*) const {}

  ~Holder() {
    EXPECT_FALSE(ref);
    EXPECT_FALSE(weak_ref);
    destructor_callcount++;
  }

  cppgc::subtle::CrossThreadPersistent<GCed<1>> ref;
  cppgc::subtle::WeakCrossThreadPersistent<GCed<1>> weak_ref;
};

// static
size_t Holder::destructor_callcount;

}  // namespace

TEST_F(SweeperTest, CrossThreadPersistentCanBeClearedFromOtherThread) {
  Holder::destructor_callcount = 0;
  auto* holder = MakeGarbageCollected<Holder>(GetAllocationHandle());

  auto remote_heap = cppgc::Heap::Create(GetPlatformHandle());
  // The case below must be able to clear both, the CTP and WCTP.
  holder->ref =
      MakeGarbageCollected<GCed<1>>(remote_heap->GetAllocationHandle());
  holder->weak_ref =
      MakeGarbageCollected<GCed<1>>(remote_heap->GetAllocationHandle());

  testing::TestPlatform::DisableBackgroundTasksScope no_concurrent_sweep_scope(
      GetPlatformHandle().get());
  Heap::From(GetHeap())->CollectGarbage(
      {CollectionType::kMajor, StackState::kNoHeapPointers,
       GCConfig::MarkingType::kAtomic,
       GCConfig::SweepingType::kIncrementalAndConcurrent});
  // `holder` is unreachable (as the stack is not scanned) and will be
  // reclaimed. Its payload memory is generally poisoned at this point. The
  // CrossThreadPersistent slot should be unpoisoned.

  // Terminate the remote heap which should also clear `holder->ref`. The slot
  // for `ref` should have been unpoisoned by the GC.
  Heap::From(remote_heap.get())->Terminate();

  // Finish the sweeper which will find the CrossThreadPersistent in cleared
  // state.
  Heap::From(GetHeap())->sweeper().FinishIfRunning();
  EXPECT_EQ(1u, Holder::destructor_callcount);
}

TEST_F(SweeperTest, WeakCrossThreadPersistentCanBeClearedFromOtherThread) {
  Holder::destructor_callcount = 0;
  auto* holder = MakeGarbageCollected<Holder>(GetAllocationHandle());

  auto remote_heap = cppgc::Heap::Create(GetPlatformHandle());
  holder->weak_ref =
      MakeGarbageCollected<GCed<1>>(remote_heap->GetAllocationHandle());

  testing::TestPlatform::DisableBackgroundTasksScope no_concurrent_sweep_scope(
      GetPlatformHandle().get());
  static constexpr GCConfig config = {
      CollectionType::kMajor, StackState::kNoHeapPointers,
      GCConfig::MarkingType::kAtomic,
      GCConfig::SweepingType::kIncrementalAndConcurrent};
  Heap::From(GetHeap())->CollectGarbage(config);
  // `holder` is unreachable (as the stack is not scanned) and will be
  // reclaimed. Its payload memory is generally poisoned at this point. The
  // WeakCrossThreadPersistent slot should be unpoisoned during clearing.

  // GC in the remote heap should also clear `holder->weak_ref`. The slot for
  // `weak_ref` should be unpoisoned by the GC.
  Heap::From(remote_heap.get())
      ->CollectGarbage({CollectionType::kMajor, StackState::kNoHeapPointers,
                        GCConfig::MarkingType::kAtomic,
                        GCConfig::SweepingType::kAtomic});

  // Finish the sweeper which will find the CrossThreadPersistent in cleared
  // state.
  Heap::From(GetHeap())->sweeper().FinishIfRunning();
  EXPECT_EQ(1u, Holder::destructor_callcount);
}

TEST_F(SweeperTest, SweepOnAllocationTakeLastFreeListEntry) {
  // The test allocates the following layout:
  // |--object-A--|-object-B-|--object-A--|---free-space---|
  // Objects A are reachable, whereas object B is not. sizeof(B) is smaller than
  // that of A. The test starts garbage-collection with lazy sweeping, then
  // tries to allocate object A, expecting the allocation to end up on the same
  // page at the free-space.
  using GCedA = GCed<256>;
  using GCedB = GCed<240>;

  PreciseGC();

  // Allocate the layout.
  Persistent<GCedA> a1 = MakeGarbageCollected<GCedA>(GetAllocationHandle());
  MakeGarbageCollected<GCedB>(GetAllocationHandle());
  Persistent<GCedA> a2 = MakeGarbageCollected<GCedA>(GetAllocationHandle());
  ConstAddress free_space_start =
      ObjectView<>(HeapObjectHeader::FromObject(a2.Get())).End();

  // Start the GC without sweeping.
  testing::TestPlatform::DisableBackgroundTasksScope no_concurrent_sweep_scope(
      GetPlatformHandle().get());
  static constexpr GCConfig config = {
      CollectionType::kMajor, StackState::kNoHeapPointers,
      GCConfig::MarkingType::kAtomic,
      GCConfig::SweepingType::kIncrementalAndConcurrent};
  Heap::From(GetHeap())->CollectGarbage(config);

  // Allocate and sweep.
  const GCedA* allocated_after_sweeping =
      MakeGarbageCollected<GCedA>(GetAllocationHandle());
  EXPECT_EQ(free_space_start,
            reinterpret_cast<ConstAddress>(
                &HeapObjectHeader::FromObject(allocated_after_sweeping)));
}

}  // namespace internal
}  // namespace cppgc
