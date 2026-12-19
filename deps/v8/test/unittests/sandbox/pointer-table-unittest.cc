// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>

#include "include/v8-internal.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/handles/handles-inl.h"
#include "src/objects/js-objects.h"
#include "src/sandbox/cppheap-pointer-table-inl.h"
#include "src/sandbox/cppheap-pointer-table.h"
#include "src/sandbox/external-pointer-table-inl.h"
#include "src/sandbox/external-pointer-table.h"
#include "test/unittests/heap/heap-utils.h"  // For ManualGCScope
#include "test/unittests/test-utils.h"

#ifdef V8_COMPRESS_POINTERS

namespace v8::internal {

template <typename Table>
struct PointerTableTraits;

template <>
struct PointerTableTraits<CppHeapPointerTable> {
  using Handle = CppHeapPointerHandle;
};

template <>
struct PointerTableTraits<ExternalPointerTable> {
  using Handle = ExternalPointerHandle;
};

class DummyCppHeapObject final
    : public cppgc::GarbageCollected<DummyCppHeapObject> {
 public:
  void Trace(cppgc::Visitor*) const {}
};

class PointerTableTest : public TestWithContext {
 public:
  struct NoopDeleter {
    void operator()(void*) const {}
  };
  template <typename Handle>
  using StoredHandlePtr = std::unique_ptr<Handle, NoopDeleter>;

  PointerTableTest()
      : handle_storage_(i_isolate()->factory()->NewByteArray(
            kHandleStorageSize, AllocationType::kOld)) {
    v8_flags.stress_compaction.Set(true);
  }

  Address NewCppHeapObjectAddress() {
    auto& handle = reinterpret_cast<v8::Isolate*>(i_isolate())
                       ->GetCppHeap()
                       ->GetAllocationHandle();
    auto* object = cppgc::MakeGarbageCollected<DummyCppHeapObject>(handle);
    cpp_heap_objects_.emplace_back(object);
    return reinterpret_cast<Address>(object);
  }

  template <typename Table>
  class SpaceScope {
   public:
    using Space = typename Table::Space;
    explicit SpaceScope(Table* table) : table_(table) {
      table_->InitializeSpace(&space_);
    }
    ~SpaceScope() { table_->TearDownSpace(&space_); }

    Space* get() { return &space_; }
    Space* operator->() { return &space_; }
    explicit operator Space*() { return &space_; }

   private:
    Table* table_;
    Space space_;
  };

  template <typename Table, typename Tag>
  typename PointerTableTraits<Table>::Handle* AllocateEntry(
      Table& table, typename Table::Space* space, Address val, Tag tag,
      std::vector<StoredHandlePtr<typename PointerTableTraits<Table>::Handle>>&
          handles) {
    auto handle = AllocateEntry(table, space, val, tag);
    handles.push_back(std::move(handle));
    return handles.back().get();
  }

  template <typename Table, typename Tag>
  StoredHandlePtr<typename PointerTableTraits<Table>::Handle> AllocateEntry(
      Table& table, typename Table::Space* space, Address val, Tag tag) {
    using Handle = typename PointerTableTraits<Table>::Handle;
    CHECK_LE(handle_storage_used_ + sizeof(Handle), kHandleStorageSize);
    StoredHandlePtr<Handle> handle(reinterpret_cast<Handle*>(
        handle_storage_->begin() + handle_storage_used_));
    handle_storage_used_ += sizeof(Handle);
    *handle = table.AllocateAndInitializeEntry(space, val, tag);
    return handle;
  }

  template <typename Table, typename Tag>
  std::vector<StoredHandlePtr<typename PointerTableTraits<Table>::Handle>>
  FillFirstSegment(Table& table, typename Table::Space* space, Address val,
                   Tag tag) {
    using Handle = typename PointerTableTraits<Table>::Handle;
    std::vector<StoredHandlePtr<Handle>> handles;
    do {
      AllocateEntry(table, space, val, tag, handles);
    } while (space->freelist_length() > 0);
    CHECK_EQ(1, space->NumSegmentsForTesting());
    return handles;
  }

  void MarkAll(
      ExternalPointerTable& table, ExternalPointerTable::Space* space,
      const std::vector<StoredHandlePtr<ExternalPointerHandle>>& handles,
      ExternalPointerTagRange tag_range) {
    for (const auto& handle : handles) {
      table.Mark(space, *handle, reinterpret_cast<Address>(handle.get()),
                 tag_range);
    }
  }

  void MarkAll(
      CppHeapPointerTable& table, CppHeapPointerTable::Space* space,
      const std::vector<StoredHandlePtr<CppHeapPointerHandle>>& handles) {
    for (const auto& handle : handles) {
      table.Mark(space, *handle, reinterpret_cast<Address>(handle.get()));
    }
  }

 private:
  // Handles are stored in a byte array on the V8 heap. This is only required
  // when V8_COMPRESS_CPPHEAP_POINTERS is enabled, where evacuation entries
  // store the handle location as a cage offset, but done unconditionally to
  // avoid splitting the tests.
  static constexpr int kHandleStorageSize = kMaxRegularHeapObjectSize;

  IndirectHandle<ByteArray> handle_storage_;
  size_t handle_storage_used_ = 0;
  std::vector<cppgc::Persistent<DummyCppHeapObject>> cpp_heap_objects_;
};

struct DummyAddress {
  // NOLINTNEXTLINE
  operator Address() const { return reinterpret_cast<Address>(&value); }
  int value = 0;
};

TEST_F(PointerTableTest, ExternalPointerTableCompaction) {
  auto& table = i_isolate()->external_pointer_table();
  SpaceScope<ExternalPointerTable> space(&table);

  DummyAddress val1;
  DummyAddress val2;

  // Allocate one entry that will be dead (unmarked) to leave a free slot in the
  // first segment.
  auto dead_handle =
      AllocateEntry(table, space.get(), val1, kLastExternalTypeTag);

  auto handles =
      FillFirstSegment(table, space.get(), val1, kLastExternalTypeTag);

  // Allocate one more entry, which must end up on a new segment.
  auto target_loc =
      AllocateEntry(table, space.get(), val2, kLastExternalTypeTag);
  CHECK_EQ(2, space->NumSegmentsForTesting());
  ExternalPointerHandle original_handle = *target_loc;

  // Simulate a sweep where dead_handle is dead (unmarked) and all other entries
  // are marked.
  MarkAll(table, space.get(), handles, kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()), kLastExternalTypeTag);
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CHECK_GE(space->freelist_length(), 1u);

  // Now perform compaction. Start compaction and mark all live entries.
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  MarkAll(table, space.get(), handles, kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()), kLastExternalTypeTag);

  // Sweeping should now evacuate target_loc into the first segment and
  // deallocate the second segment.
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(1, space->NumSegmentsForTesting());
  CHECK_NE(original_handle, *target_loc);
  CHECK_EQ(val2, table.Get(*target_loc, kLastExternalTypeTag));
}

TEST_F(PointerTableTest, CppHeapPointerTableCompaction) {
  CppHeapPointerTable& table = i_isolate()->cpp_heap_pointer_table();
  SpaceScope<CppHeapPointerTable> space(&table);

  const Address val1 = NewCppHeapObjectAddress();
  const Address val2 = NewCppHeapObjectAddress();

  // Allocate one entry that will be dead (unmarked) to leave a free slot in the
  // first segment.
  auto dead_handle = AllocateEntry(table, space.get(), val1,
                                   CppHeapPointerTag::kFirstObjectWrappableTag);

  auto handles = FillFirstSegment(table, space.get(), val1,
                                  CppHeapPointerTag::kFirstObjectWrappableTag);

  // Allocate one more entry, which must end up on a new segment.
  auto target_loc = AllocateEntry(table, space.get(), val2,
                                  CppHeapPointerTag::kFirstObjectWrappableTag);
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CppHeapPointerHandle original_handle = *target_loc;

  // Simulate a sweep where dead_handle is dead (unmarked) and all other entries
  // are marked.
  MarkAll(table, space.get(), handles);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()));
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CHECK_GE(space->freelist_length(), 1u);

  // Now perform compaction. Start compaction and mark all live entries.
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  MarkAll(table, space.get(), handles);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()));

  // Sweeping should now evacuate target_loc into the first segment and
  // deallocate the second segment.
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(1, space->NumSegmentsForTesting());
  CHECK_NE(original_handle, *target_loc);
  CHECK_EQ(val2,
           table.Get(*target_loc, CppHeapPointerTag::kFirstObjectWrappableTag));
}

TEST_F(PointerTableTest, CppHeapPointerTableFieldInvalidation) {
  auto& table = i_isolate()->cpp_heap_pointer_table();
  SpaceScope<CppHeapPointerTable> space(&table);

  const Address val = NewCppHeapObjectAddress();

  // Allocate one entry that will be dead (unmarked) to leave a free slot in the
  // first segment.
  auto dead_handle = AllocateEntry(table, space.get(), val,
                                   CppHeapPointerTag::kFirstObjectWrappableTag);

  auto handles = FillFirstSegment(table, space.get(), val,
                                  CppHeapPointerTag::kFirstObjectWrappableTag);

  // Allocate entry on second segment.
  auto target_loc = AllocateEntry(table, space.get(), val,
                                  CppHeapPointerTag::kFirstObjectWrappableTag);
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CppHeapPointerHandle handle_before_sweep = *target_loc;

  // Free slot 0 on first segment by marking the other handles.
  MarkAll(table, space.get(), handles);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()));
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CHECK_GE(space->freelist_length(), 1u);

  // Start compaction and mark all live entries, creating an evacuation entry
  // for target_loc.
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  MarkAll(table, space.get(), handles);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()));

  // Invalidate the field pointing to target_loc before sweeping.
  space->NotifyCppHeapPointerFieldInvalidated(
      reinterpret_cast<Address>(target_loc.get()));

  // Sweeping should abort evacuation of target_loc because its field was
  // invalidated.
  table.SweepAndCompact(space.get(), i_isolate()->counters());

  // Because target_loc evacuation bailed out, its old entry on segment 2 is
  // dead and segment 2 is deallocated.
  CHECK_EQ(1, space->NumSegmentsForTesting());
  CHECK_EQ(handle_before_sweep, *target_loc);
}

TEST_F(PointerTableTest, CppHeapPointerTableHandleOverwriteBailouts) {
  auto& table = i_isolate()->cpp_heap_pointer_table();
  SpaceScope<CppHeapPointerTable> space(&table);

  const Address val1 = NewCppHeapObjectAddress();
  const Address val2 = NewCppHeapObjectAddress();

  // Allocate two entries that will be dead (unmarked) to leave free slots in
  // the first segment.
  auto dead_handle1 = AllocateEntry(
      table, space.get(), val1, CppHeapPointerTag::kFirstObjectWrappableTag);
  auto dead_handle2 = AllocateEntry(
      table, space.get(), val1, CppHeapPointerTag::kFirstObjectWrappableTag);

  auto handles = FillFirstSegment(table, space.get(), val1,
                                  CppHeapPointerTag::kFirstObjectWrappableTag);

  // Allocate two entries on second segment.
  auto target_loc_null = AllocateEntry(
      table, space.get(), val2, CppHeapPointerTag::kFirstObjectWrappableTag);
  auto target_loc_valid = AllocateEntry(
      table, space.get(), val2, CppHeapPointerTag::kFirstObjectWrappableTag);
  CHECK_EQ(2, space->NumSegmentsForTesting());

  // Free slots 0 and 1 on first segment by marking the other handles.
  MarkAll(table, space.get(), handles);
  table.Mark(space.get(), *target_loc_null,
             reinterpret_cast<Address>(target_loc_null.get()));
  table.Mark(space.get(), *target_loc_valid,
             reinterpret_cast<Address>(target_loc_valid.get()));
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CHECK_GE(space->freelist_length(), 2u);

  // Start compaction and mark all live entries, creating evacuation entries.
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  MarkAll(table, space.get(), handles);
  table.Mark(space.get(), *target_loc_null,
             reinterpret_cast<Address>(target_loc_null.get()));
  table.Mark(space.get(), *target_loc_valid,
             reinterpret_cast<Address>(target_loc_valid.get()));

  // Simulate mutator overwriting handles after evacuation entries were created:
  // 1. Overwrite with null handle.
  *target_loc_null = kNullCppHeapPointerHandle;
  // 2. Overwrite with a valid handle below the compaction frontier (from
  // segment 1).
  CppHeapPointerHandle pre_frontier_handle = *handles[0];
  *target_loc_valid = pre_frontier_handle;

  // Sweeping should detect the overwritten handles and bail out of evacuating
  // both entries.
  table.SweepAndCompact(space.get(), i_isolate()->counters());

  CHECK_EQ(1, space->NumSegmentsForTesting());
  CHECK_EQ(kNullCppHeapPointerHandle, *target_loc_null);
  CHECK_EQ(pre_frontier_handle, *target_loc_valid);
  CHECK_EQ(val1, table.Get(*target_loc_valid,
                           CppHeapPointerTag::kFirstObjectWrappableTag));
}

TEST_F(PointerTableTest, ExternalPointerTableFieldInvalidation) {
  auto& table = i_isolate()->external_pointer_table();
  SpaceScope<ExternalPointerTable> space(&table);

  DummyAddress val;

  // Allocate one entry that will be dead (unmarked) to leave a free slot in the
  // first segment.
  auto dead_handle =
      AllocateEntry(table, space.get(), val, kLastExternalTypeTag);

  auto handles =
      FillFirstSegment(table, space.get(), val, kLastExternalTypeTag);

  // Allocate entry on second segment.
  auto target_loc =
      AllocateEntry(table, space.get(), val, kLastExternalTypeTag);
  CHECK_EQ(2, space->NumSegmentsForTesting());
  ExternalPointerHandle handle_before_sweep = *target_loc;

  // Free slot 0 on first segment by marking the other handles.
  MarkAll(table, space.get(), handles, kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()), kLastExternalTypeTag);
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CHECK_GE(space->freelist_length(), 1u);

  // Start compaction and mark all live entries, creating an evacuation entry
  // for target_loc.
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  MarkAll(table, space.get(), handles, kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc,
             reinterpret_cast<Address>(target_loc.get()), kLastExternalTypeTag);

  // Invalidate the field pointing to target_loc before sweeping.
  space->NotifyExternalPointerFieldInvalidated(
      reinterpret_cast<Address>(target_loc.get()), kLastExternalTypeTag);

  // Sweeping should abort evacuation of target_loc because its field was
  // invalidated.
  table.SweepAndCompact(space.get(), i_isolate()->counters());

  // Because target_loc evacuation bailed out, its old entry on segment 2 is
  // dead and segment 2 is deallocated.
  CHECK_EQ(1, space->NumSegmentsForTesting());
  CHECK_EQ(handle_before_sweep, *target_loc);
}

TEST_F(PointerTableTest, ExternalPointerTableHandleOverwriteBailouts) {
  auto& table = i_isolate()->external_pointer_table();
  SpaceScope<ExternalPointerTable> space(&table);

  DummyAddress val1;
  DummyAddress val2;

  // Allocate two entries that will be dead (unmarked) to leave free slots in
  // the first segment.
  auto dead_handle1 =
      AllocateEntry(table, space.get(), val1, kLastExternalTypeTag);
  auto dead_handle2 =
      AllocateEntry(table, space.get(), val1, kLastExternalTypeTag);

  auto handles =
      FillFirstSegment(table, space.get(), val1, kLastExternalTypeTag);

  // Allocate two entries on second segment.
  auto target_loc_null =
      AllocateEntry(table, space.get(), val2, kLastExternalTypeTag);
  auto target_loc_valid =
      AllocateEntry(table, space.get(), val2, kLastExternalTypeTag);
  CHECK_EQ(2, space->NumSegmentsForTesting());

  // Free slots 0 and 1 on first segment by marking the other handles.
  MarkAll(table, space.get(), handles, kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc_null,
             reinterpret_cast<Address>(target_loc_null.get()),
             kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc_valid,
             reinterpret_cast<Address>(target_loc_valid.get()),
             kLastExternalTypeTag);
  table.SweepAndCompact(space.get(), i_isolate()->counters());
  CHECK_EQ(2, space->NumSegmentsForTesting());
  CHECK_GE(space->freelist_length(), 2u);

  // Start compaction and mark all live entries, creating evacuation entries.
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  MarkAll(table, space.get(), handles, kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc_null,
             reinterpret_cast<Address>(target_loc_null.get()),
             kLastExternalTypeTag);
  table.Mark(space.get(), *target_loc_valid,
             reinterpret_cast<Address>(target_loc_valid.get()),
             kLastExternalTypeTag);

  // Simulate mutator overwriting handles after evacuation entries were created:
  // 1. Overwrite with null handle.
  *target_loc_null = kNullExternalPointerHandle;
  // 2. Overwrite with a valid handle below the compaction frontier (from
  // segment 1).
  ExternalPointerHandle pre_frontier_handle = *handles[0];
  *target_loc_valid = pre_frontier_handle;

  // Sweeping should detect the overwritten handles and bail out of evacuating
  // both entries.
  table.SweepAndCompact(space.get(), i_isolate()->counters());

  CHECK_EQ(1, space->NumSegmentsForTesting());
  CHECK_EQ(kNullExternalPointerHandle, *target_loc_null);
  CHECK_EQ(pre_frontier_handle, *target_loc_valid);
  CHECK_EQ(val1, table.Get(*target_loc_valid, kLastExternalTypeTag));
}

TEST_F(PointerTableTest, ExternalPointerTableSweepRetainsEmptySegments) {
  ExternalPointerTable& table = i_isolate()->external_pointer_table();
  SpaceScope<ExternalPointerTable> space(&table);

  DummyAddress val;

  // Allocate 7 full segments one by one so handles are grouped by segment
  // without relying on entry-size or LSan handle-scaling details.
  std::vector<std::vector<ExternalPointerHandle>> seg_handles(7);
  for (size_t s = 0; s < seg_handles.size(); ++s) {
    do {
      seg_handles[s].push_back(table.AllocateAndInitializeEntry(
          space.get(), val, kLastExternalTypeTag));
    } while (space->freelist_length() > 0);
    CHECK_EQ(s + 1, space->NumSegmentsForTesting());
  }
  std::sort(
      seg_handles.begin(), seg_handles.end(),
      [](const std::vector<ExternalPointerHandle>& a,
         const std::vector<ExternalPointerHandle>& b) { return a[0] < b[0]; });
  const uint32_t entries_per_segment =
      static_cast<uint32_t>(seg_handles[0].size());
  const size_t segment_size =
      entries_per_segment * sizeof(ExternalPointerTableEntry);

  // Layout by ascending segment index (cap = 3 segments):
  //   seg 0: empty   (retained #1, before all partials)
  //   seg 1: partial (1 live entry in the middle)
  //   seg 2: empty   (retained #2, adjacent empty)
  //   seg 3: empty   (retained #3, adjacent empty between partials)
  //   seg 4: partial (1 live entry at the last slot)
  //   seg 5: full    (all live)
  //   seg 6: empty   (excess -> freed)
  ExternalPointerHandle live_partial1 = seg_handles[1][entries_per_segment / 2];
  ExternalPointerHandle live_partial4 = seg_handles[4][entries_per_segment - 1];
  table.Mark(space.get(), live_partial1,
             reinterpret_cast<Address>(&live_partial1), kLastExternalTypeTag);
  table.Mark(space.get(), live_partial4,
             reinterpret_cast<Address>(&live_partial4), kLastExternalTypeTag);
  for (ExternalPointerHandle& h : seg_handles[5]) {
    table.Mark(space.get(), h, reinterpret_cast<Address>(&h),
               kLastExternalTypeTag);
  }

  const uint32_t expected_live = 2 + entries_per_segment;
  const uint32_t expected_free = 5 * entries_per_segment - 2;
  CHECK_EQ(expected_live,
           table.Sweep(space.get(), i_isolate()->counters(), 3 * segment_size));
  CHECK_EQ(6u, space->NumSegmentsForTesting());
  CHECK_EQ(expected_free, space->freelist_length());
  CHECK_EQ(val, table.Get(live_partial1, kLastExternalTypeTag));
  CHECK_EQ(val, table.Get(live_partial4, kLastExternalTypeTag));
  CHECK_EQ(val, table.Get(seg_handles[5][0], kLastExternalTypeTag));
  table.Verify(i_isolate(), space.get());

  // Re-allocating all free entries stays strictly ascending and strictly below
  // the freed segment (seg 6) without growing the table.
  ExternalPointerHandle prev_handle = kNullExternalPointerHandle;
  for (uint32_t i = 0; i < expected_free; ++i) {
    ExternalPointerHandle h = table.AllocateAndInitializeEntry(
        space.get(), val, kLastExternalTypeTag);
    CHECK_GT(h, prev_handle);
    CHECK_LT(h, seg_handles[6][0]);
    prev_handle = h;
  }
  CHECK_EQ(6u, space->NumSegmentsForTesting());
  CHECK_EQ(0u, space->freelist_length());

  // Decay with a surviving entry:
  // 1. 6 active segments with 1 survivor -> keeps 1 partial + 2 empty (cap 2).
  // 2. 1 non-free entry (survivor), 0 new allocs -> trims to 1 partial + 1
  //    empty.
  // 3. Survivor dies -> retains 1 empty segment.
  // 4. 0 non-free entries -> decays to 0 segments.
  table.Mark(space.get(), live_partial1,
             reinterpret_cast<Address>(&live_partial1), kLastExternalTypeTag);
  CHECK_EQ(1u,
           table.Sweep(space.get(), i_isolate()->counters(), 2 * segment_size));
  CHECK_EQ(3u, space->NumSegmentsForTesting());
  CHECK_EQ(3u * entries_per_segment - 1, space->freelist_length());

  table.Mark(space.get(), live_partial1,
             reinterpret_cast<Address>(&live_partial1), kLastExternalTypeTag);
  CHECK_EQ(1u,
           table.Sweep(space.get(), i_isolate()->counters(), 2 * segment_size));
  CHECK_EQ(2u, space->NumSegmentsForTesting());
  CHECK_EQ(2u * entries_per_segment - 1, space->freelist_length());

  CHECK_EQ(0u,
           table.Sweep(space.get(), i_isolate()->counters(), 2 * segment_size));
  CHECK_EQ(1u, space->NumSegmentsForTesting());
  CHECK_EQ(entries_per_segment, space->freelist_length());

  CHECK_EQ(0u,
           table.Sweep(space.get(), i_isolate()->counters(), 2 * segment_size));
  CHECK_EQ(0u, space->NumSegmentsForTesting());
  CHECK_EQ(0u, space->freelist_length());

  // ManagedResource entries in a retained empty segment are detached during
  // Sweep so subsequent zapping cannot clobber a reallocated entry.
  struct TestManagedResource : ExternalPointerTable::ManagedResource {};
  TestManagedResource resource;
  ExternalPointerHandle managed_handle = table.AllocateAndInitializeEntry(
      space.get(), reinterpret_cast<Address>(&resource),
      kArrayBufferExtensionTag);
  CHECK_EQ(0u, table.Sweep(space.get(), i_isolate()->counters(), segment_size));
  CHECK_EQ(1u, space->NumSegmentsForTesting());
  CHECK_EQ(entries_per_segment, space->freelist_length());
  ExternalPointerHandle reused =
      table.AllocateAndInitializeEntry(space.get(), val, kLastExternalTypeTag);
  CHECK_EQ(managed_handle, reused);
  resource.ZapExternalPointerTableEntry();
  CHECK_EQ(val, table.Get(reused, kLastExternalTypeTag));
  table.Verify(i_isolate(), space.get());
  CHECK_EQ(0u, table.Sweep(space.get(), i_isolate()->counters(), 0));
  CHECK_EQ(0u, space->NumSegmentsForTesting());

  // SweepAndCompact and EvacuateAndSweepAndCompact (including when compaction
  // activates on retained empty segments) both free all empty segments.
  for (uint32_t i = 0; i < 2 * entries_per_segment; ++i) {
    table.AllocateAndInitializeEntry(space.get(), val, kLastExternalTypeTag);
  }
  CHECK_EQ(0u,
           table.Sweep(space.get(), i_isolate()->counters(), 2 * segment_size));
  CHECK_EQ(2u, space->NumSegmentsForTesting());
  CHECK_EQ(0u, table.SweepAndCompact(space.get(), i_isolate()->counters()));
  CHECK_EQ(0u, space->NumSegmentsForTesting());
  CHECK_EQ(0u, space->freelist_length());

  for (uint32_t i = 0; i < 2 * entries_per_segment; ++i) {
    table.AllocateAndInitializeEntry(space.get(), val, kLastExternalTypeTag);
  }
  CHECK_EQ(0u,
           table.Sweep(space.get(), i_isolate()->counters(), 2 * segment_size));
  CHECK_EQ(2u, space->NumSegmentsForTesting());
  space->StartCompactingIfNeeded();
  CHECK(space->IsCompacting());
  SpaceScope<ExternalPointerTable> old_space(&table);
  CHECK_EQ(0u, table.EvacuateAndSweepAndCompact(old_space.get(), space.get(),
                                                i_isolate()->counters()));
  CHECK_EQ(0u, space->NumSegmentsForTesting());
  CHECK_EQ(0u, space->freelist_length());
  CHECK_EQ(0u, old_space->NumSegmentsForTesting());
  CHECK_EQ(0u, old_space->freelist_length());
}

}  // namespace v8::internal

#endif  // V8_COMPRESS_POINTERS
