// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_UNITTESTS_ASSEMBLER_WRITE_BARRIER_TEST_HELPER_H_
#define V8_UNITTESTS_ASSEMBLER_WRITE_BARRIER_TEST_HELPER_H_

#include "src/common/assert-scope.h"
#include "src/common/globals.h"
#include "src/common/scoped-modification.h"
#include "src/execution/simulator.h"
#include "src/heap/factory.h"
#include "src/heap/heap-allocator.h"
#include "src/heap/heap-layout.h"
#include "src/heap/linear-allocation-area.h"
#include "test/unittests/test-utils.h"

namespace v8::internal {

// The generated stub returns 1 for a jump to `ok` and 0 for fallthrough to
// the C++ verifier. It never performs a store or calls the verifier itself.
inline void TestPreCheckSkippedWriteBarrier(
    Isolate* isolate, GeneratedCode<int, Address, Address, Address> check) {
  HandleScope scope(isolate);
  DirectHandle<FixedArray> value = isolate->factory()->NewFixedArray(1);
  DirectHandle<FixedArray> old =
      isolate->factory()->NewFixedArray(4, AllocationType::kOld);
  // Allocate this host last so a later allocation cannot promote it.
  DirectHandle<FixedArray> young = isolate->factory()->NewFixedArray(4);
  DisallowGarbageCollection no_gc;
  const Address mutable_value = (*value).ptr();
  const Address read_only = ReadOnlyRoots(isolate).undefined_value().ptr();
  const Address root = isolate->isolate_root();
  HeapAllocator* allocator = isolate->heap()->allocator();
  const Address saved_last = allocator->last_young_allocation();

  auto test_host = [&](Tagged<FixedArray> host, int expected) {
    // With an empty LAB only an exact match can take the allocation shortcut.
    LinearAllocationArea& lab = isolate->isolate_data()->new_allocation_info();
    ScopedModification<LinearAllocationArea> restore_lab(&lab, {});
    allocator->set_last_young_allocation(host.address());
    EXPECT_EQ(expected, check.Call(host.ptr(), mutable_value, root));
    EXPECT_EQ(1, check.Call(host.ptr(), read_only, root));

    // Model a folded allocation with aligned addresses inside the same array.
    // The precheck only reads the page flags, not the object contents.
    constexpr int kStep = 2 * kTaggedSize;
    const Address base = host.address();
    lab.Reset(base, base + 2 * kStep);
    lab.IncrementTop(2 * kStep);
    EXPECT_EQ(expected, check.Call(host.ptr() + kStep, mutable_value, root));
    EXPECT_EQ(0, check.Call(lab.top() + kHeapObjectTag, mutable_value, root));

    // An earlier object in the same LAB isn't part of the last allocation.
    allocator->set_last_young_allocation(base + kStep);
    EXPECT_EQ(0, check.Call(host.ptr(), mutable_value, root));
    allocator->set_last_young_allocation(kNullAddress);
    EXPECT_EQ(0, check.Call(host.ptr(), mutable_value, root));
    EXPECT_EQ(1, check.Call(host.ptr(), read_only, root));
  };
  test_host(*old, 0);
#if CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
  // The last tagged address in the read-only reservation passes, but the
  // first tagged address past it must fall through to the C++ verifier.
  const Address reservation_end =
      isolate->cage_base() + kContiguousReadOnlyReservationSize;
  EXPECT_EQ(1,
            check.Call((*old).ptr(),
                       reservation_end - kTaggedSize + kHeapObjectTag, root));
  EXPECT_EQ(0,
            check.Call((*old).ptr(), reservation_end + kHeapObjectTag, root));
#endif
  test_host(*young, TrustedHeapLayout::InYoungGeneration(*young) ? 1 : 0);
  allocator->set_last_young_allocation(saved_last);
}

}  // namespace v8::internal

#endif  // V8_UNITTESTS_ASSEMBLER_WRITE_BARRIER_TEST_HELPER_H_
