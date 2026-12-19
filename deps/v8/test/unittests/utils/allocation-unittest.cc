// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/utils/allocation.h"

#if V8_OS_POSIX
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#endif  // V8_OS_POSIX

#include <limits>
#include <vector>

#include "include/libplatform/libplatform.h"
#include "include/v8-initialization.h"
#include "src/flags/flags.h"
#include "src/init/isolate-group.h"
#include "src/init/v8.h"
#include "src/zone/accounting-allocator.h"
#include "src/zone/zone-segment.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {
namespace allocation_unittest {

// TODO(eholk): Add a windows version of permissions tests.
#if V8_OS_POSIX
namespace {

// These tests make sure the routines to allocate memory do so with the correct
// permissions.
//
// Unfortunately, there is no API to find the protection of a memory address,
// so instead we test permissions by installing a signal handler, probing a
// memory location and recovering from the fault.
//
// We don't test the execution permission because to do so we'd have to
// dynamically generate code and test if we can execute it.

class MemoryAllocationPermissionsTest : public TestWithPlatform {
  static void SignalHandler(int signal, siginfo_t* info, void*) {
#if V8_HAS_PKU_SUPPORT
    // Since we use siglongjmp to "return" from the signal handler, we need to
    // restore pkey permissions with full access here. Normally we would only
    // give the signal handler read access.
    const bool kNeedsFullAccess = true;
    v8::base::MemoryProtectionKey::
        SetDefaultPermissionsForAllKeysInSignalHandler(kNeedsFullAccess);
#endif  // V8_HAS_PKU_SUPPORT
    siglongjmp(continuation_, 1);
  }
  struct sigaction old_action_;
// On Mac, sometimes we get SIGBUS instead of SIGSEGV.
#if V8_OS_DARWIN
  struct sigaction old_bus_action_;
#endif

 protected:
  void SetUp() override {
    struct sigaction action;
    action.sa_sigaction = SignalHandler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, &old_action_);
#if V8_OS_DARWIN
    sigaction(SIGBUS, &action, &old_bus_action_);
#endif
  }

  void TearDown() override {
    // Be a good citizen and restore the old signal handler.
    sigaction(SIGSEGV, &old_action_, nullptr);
#if V8_OS_DARWIN
    sigaction(SIGBUS, &old_bus_action_, nullptr);
#endif
  }

 public:
  static sigjmp_buf continuation_;

  enum class MemoryAction { kRead, kWrite };

  void ProbeMemory(volatile int* buffer, MemoryAction action,
                   bool should_succeed) {
    const int save_sigs = 1;
    if (!sigsetjmp(continuation_, save_sigs)) {
      switch (action) {
        case MemoryAction::kRead: {
          // static_cast to remove the reference and force a memory read.
          USE(static_cast<int>(*buffer));
          break;
        }
        case MemoryAction::kWrite: {
          *buffer = 0;
          break;
        }
      }
      if (should_succeed) {
        SUCCEED();
      } else {
        FAIL();
      }
      return;
    }
    if (should_succeed) {
      FAIL();
    } else {
      SUCCEED();
    }
  }

  void TestPermissions(PageAllocator::Permission permission, bool can_read,
                       bool can_write) {
    v8::PageAllocator* page_allocator =
        v8::internal::GetPlatformPageAllocator();
    const size_t page_size = page_allocator->AllocatePageSize();
    int* buffer = static_cast<int*>(
        AllocatePages(page_allocator, page_size, page_size, permission));
    ProbeMemory(buffer, MemoryAction::kRead, can_read);
    ProbeMemory(buffer, MemoryAction::kWrite, can_write);
    FreePages(page_allocator, buffer, page_size);
  }
};

sigjmp_buf MemoryAllocationPermissionsTest::continuation_;

}  // namespace

// TODO(almuthanna): This test was skipped because it causes a crash when it is
// ran on Fuchsia. This issue should be solved later on
// Ticket: https://crbug.com/1028617
#if !defined(V8_TARGET_OS_FUCHSIA)
TEST_F(MemoryAllocationPermissionsTest, DoTest) {
  TestPermissions(PageAllocator::Permission::kNoAccess, false, false);
  TestPermissions(PageAllocator::Permission::kRead, true, false);
  TestPermissions(PageAllocator::Permission::kReadWrite, true, true);
  TestPermissions(PageAllocator::Permission::kReadWriteExecute, true, true);
  TestPermissions(PageAllocator::Permission::kReadExecute, true, false);
}
#endif

#endif  // V8_OS_POSIX

// Basic tests of allocation.

class AllocationTest : public TestWithPlatform {};
using AllocationDeathTest = AllocationTest;

TEST_F(AllocationTest, AllocateAndFree) {
  size_t page_size = v8::internal::AllocatePageSize();
  CHECK_NE(0, page_size);

  v8::PageAllocator* page_allocator = v8::internal::GetPlatformPageAllocator();

  // A large allocation, aligned at native allocation granularity.
  const size_t kAllocationSize = 1 * v8::internal::MB;
  void* mem_addr =
      v8::internal::AllocatePages(page_allocator, kAllocationSize, page_size,
                                  PageAllocator::Permission::kReadWrite,
                                  PageAllocator::AllocationHint().WithAddress(
                                      page_allocator->GetRandomMmapAddr()));
  CHECK_NOT_NULL(mem_addr);
  v8::internal::FreePages(page_allocator, mem_addr, kAllocationSize);

  // A large allocation, aligned significantly beyond native granularity.
  const size_t kBigAlignment = 64 * v8::internal::MB;
  void* aligned_mem_addr = v8::internal::AllocatePages(
      page_allocator, kAllocationSize, kBigAlignment,
      PageAllocator::Permission::kReadWrite,
      PageAllocator::AllocationHint().WithAddress(
          AlignedAddress(page_allocator->GetRandomMmapAddr(), kBigAlignment)));
  CHECK_NOT_NULL(aligned_mem_addr);
  CHECK_EQ(aligned_mem_addr, AlignedAddress(aligned_mem_addr, kBigAlignment));
  v8::internal::FreePages(page_allocator, aligned_mem_addr, kAllocationSize);
}

TEST_F(AllocationTest, ReserveMemory) {
  v8::PageAllocator* page_allocator = v8::internal::GetPlatformPageAllocator();
  size_t page_size = v8::internal::AllocatePageSize();
  const size_t kAllocationSize = 1 * v8::internal::MB;
  void* mem_addr =
      v8::internal::AllocatePages(page_allocator, kAllocationSize, page_size,
                                  PageAllocator::Permission::kReadWrite,
                                  PageAllocator::AllocationHint().WithAddress(
                                      page_allocator->GetRandomMmapAddr()));
  CHECK_NE(0, page_size);
  CHECK_NOT_NULL(mem_addr);
  size_t commit_size = page_allocator->CommitPageSize();
  CHECK(v8::internal::SetPermissions(page_allocator, mem_addr, commit_size,
                                     PageAllocator::Permission::kReadWrite));
  // Check whether we can write to memory.
  int* addr = static_cast<int*>(mem_addr);
  addr[v8::internal::KB - 1] = 2;
  CHECK(v8::internal::SetPermissions(page_allocator, mem_addr, commit_size,
                                     PageAllocator::Permission::kNoAccess));
  v8::internal::FreePages(page_allocator, mem_addr, kAllocationSize);
}

TEST_F(AllocationTest, ResizeMemory) {
  v8::PageAllocator* page_allocator = v8::internal::GetPlatformPageAllocator();
  constexpr size_t kReservationSize = 10 * NormalPage::kPageSize;
  size_t page_size = v8::internal::AllocatePageSize();

  VirtualMemory reservation(
      page_allocator, kReservationSize, v8::PageAllocator::AllocationHint(),
      NormalPage::kPageSize, PageAllocator::Permission::kReadWrite);

  base::BoundedPageAllocator bpa(
      page_allocator, reservation.address(), kReservationSize,
      NormalPage::kPageSize,
      base::PageInitializationMode::kAllocatedPagesMustBeZeroInitialized,
      base::PageFreeingMode::kMakeInaccessible);

  const Address allocate_at = bpa.begin() + 8 * NormalPage::kPageSize;
  CHECK(bpa.AllocatePagesAt(allocate_at, NormalPage::kPageSize,
                            PageAllocator::Permission::kReadWrite));
  VirtualMemory allocation(&bpa, allocate_at, NormalPage::kPageSize);
  uint8_t* byte_address = reinterpret_cast<uint8_t*>(
      allocate_at + NormalPage::kPageSize - page_size);

  // Not enough space to resize the allocation to 3 pages.
  CHECK(!allocation.Resize(allocate_at, 3 * NormalPage::kPageSize,
                           PageAllocator::Permission::kReadWrite));
  // Just enough space to resize the allocation to 2 pages.
  CHECK(allocation.Resize(allocate_at, 2 * NormalPage::kPageSize,
                          PageAllocator::Permission::kReadWrite));
  CHECK_EQ(*byte_address, 0);

  // Update byte in allocation. This byte should be cleared during the following
  // Release()/Resize() cycle.
  *byte_address = 42;

  // Shrink down to slightly below 1 page.
  CHECK(allocation.Release(allocate_at + NormalPage::kPageSize - page_size));
  // Resize back to slightly below 2 pages.
  CHECK(allocation.Resize(allocate_at, 2 * NormalPage::kPageSize - page_size,
                          PageAllocator::Permission::kReadWrite));
  // Growing the allocation back again should still result in zero-initialized
  // memory.
  CHECK_EQ(*byte_address, 0);
}

TEST_F(AllocationTest, BoundedPageAllocatorInvalidSizes) {
  v8::PageAllocator* page_allocator = v8::internal::GetPlatformPageAllocator();
  constexpr size_t kReservationSize = 10 * NormalPage::kPageSize;

  VirtualMemory reservation(
      page_allocator, kReservationSize, v8::PageAllocator::AllocationHint(),
      NormalPage::kPageSize, PageAllocator::Permission::kReadWrite);

  base::BoundedPageAllocator bpa(
      page_allocator, reservation.address(), kReservationSize,
      NormalPage::kPageSize,
      base::PageInitializationMode::kAllocatedPagesMustBeZeroInitialized,
      base::PageFreeingMode::kMakeInaccessible);

  const size_t invalid_sizes[] = {
      0, kReservationSize + NormalPage::kPageSize,
      std::numeric_limits<size_t>::max(),
      static_cast<size_t>(-static_cast<intptr_t>(NormalPage::kPageSize))};

  for (size_t invalid_size : invalid_sizes) {
    CHECK_NULL(bpa.AllocatePages(nullptr, invalid_size, NormalPage::kPageSize,
                                 PageAllocator::Permission::kReadWrite));
    CHECK(!bpa.AllocatePagesAt(bpa.begin(), invalid_size,
                               PageAllocator::Permission::kReadWrite));
    CHECK(!bpa.ReserveForSharedMemoryMapping(
        reinterpret_cast<void*>(bpa.begin()), invalid_size));
    CHECK(!bpa.FreePages(reinterpret_cast<void*>(bpa.begin()), invalid_size));
    CHECK(!bpa.ReleasePages(reinterpret_cast<void*>(bpa.begin()), invalid_size,
                            0));
  }

  // ReleasePages with new_size >= size should fail gracefully.
  CHECK(!bpa.ReleasePages(reinterpret_cast<void*>(bpa.begin()),
                          NormalPage::kPageSize, NormalPage::kPageSize));
  CHECK(!bpa.ReleasePages(reinterpret_cast<void*>(bpa.begin()),
                          NormalPage::kPageSize, 2 * NormalPage::kPageSize));

  // The allocator should remain fully functional and uncorrupted.
  void* allocated =
      bpa.AllocatePages(nullptr, NormalPage::kPageSize, NormalPage::kPageSize,
                        PageAllocator::Permission::kReadWrite);
  CHECK_NOT_NULL(allocated);
  CHECK(bpa.FreePages(allocated, NormalPage::kPageSize));
}

namespace {

class FailingPageAllocator final : public v8::PageAllocator {
 public:
  explicit FailingPageAllocator(v8::PageAllocator* inner) : inner_(inner) {}

  void set_fail_decommit_and_permissions(bool fail) { fail_ = fail; }

  size_t AllocatePageSize() override { return inner_->AllocatePageSize(); }
  size_t CommitPageSize() override { return inner_->CommitPageSize(); }
  void SetRandomMmapSeed(int64_t seed) override {
    inner_->SetRandomMmapSeed(seed);
  }
  void* GetRandomMmapAddr() override { return inner_->GetRandomMmapAddr(); }
  void* AllocatePages(void* address, size_t length, size_t alignment,
                      Permission permissions) override {
    return inner_->AllocatePages(address, length, alignment, permissions);
  }
  bool FreePages(void* address, size_t length) override {
    return inner_->FreePages(address, length);
  }
  bool ReleasePages(void* address, size_t length, size_t new_length) override {
    return fail_ ? false : inner_->ReleasePages(address, length, new_length);
  }
  bool SetPermissions(void* address, size_t length,
                      Permission permissions) override {
    if (fail_ && permissions == Permission::kNoAccess) return false;
    return inner_->SetPermissions(address, length, permissions);
  }
  bool DiscardSystemPages(void* address, size_t size) override {
    return fail_ ? false : inner_->DiscardSystemPages(address, size);
  }
  bool DecommitPages(void* address, size_t size) override {
    return fail_ ? false : inner_->DecommitPages(address, size);
  }

 private:
  v8::PageAllocator* inner_;
  bool fail_ = false;
};

}  // namespace

TEST_F(AllocationTest, BoundedPageAllocatorReleaseAndFreeFailure) {
  v8::PageAllocator* platform_allocator =
      v8::internal::GetPlatformPageAllocator();
  FailingPageAllocator failing_allocator(platform_allocator);
  constexpr size_t kReservationSize = 4 * NormalPage::kPageSize;

  VirtualMemory reservation(
      platform_allocator, kReservationSize, v8::PageAllocator::AllocationHint(),
      NormalPage::kPageSize, PageAllocator::Permission::kNoAccess);

  base::BoundedPageAllocator bpa(
      &failing_allocator, reservation.address(), kReservationSize,
      NormalPage::kPageSize,
      base::PageInitializationMode::kAllocatedPagesCanBeUninitialized,
      base::PageFreeingMode::kMakeInaccessible);

  const Address base_addr = bpa.begin();
  CHECK(bpa.AllocatePagesAt(base_addr, 2 * NormalPage::kPageSize,
                            PageAllocator::Permission::kReadWrite));
  void* ptr = reinterpret_cast<void*>(base_addr);

  // Failed ReleasePages must not trim the region in RegionAllocator.
  failing_allocator.set_fail_decommit_and_permissions(true);
  CHECK(
      !bpa.ReleasePages(ptr, 2 * NormalPage::kPageSize, NormalPage::kPageSize));
  CHECK(!bpa.AllocatePagesAt(base_addr + NormalPage::kPageSize,
                             NormalPage::kPageSize,
                             PageAllocator::Permission::kReadWrite));

  // Failed FreePages must not free the region in RegionAllocator.
  CHECK(!bpa.FreePages(ptr, 2 * NormalPage::kPageSize));
  CHECK(!bpa.AllocatePagesAt(base_addr, NormalPage::kPageSize,
                             PageAllocator::Permission::kReadWrite));

  // Once permission updates succeed again, freeing the full 2-page region
  // works.
  failing_allocator.set_fail_decommit_and_permissions(false);
  CHECK(bpa.FreePages(ptr, 2 * NormalPage::kPageSize));
  CHECK(bpa.AllocatePagesAt(base_addr, 2 * NormalPage::kPageSize,
                            PageAllocator::Permission::kReadWrite));
  CHECK(bpa.FreePages(ptr, 2 * NormalPage::kPageSize));
}

TEST_F(AllocationDeathTest, BoundedPageAllocatorZeroInitializedFreeFailureOOM) {
  v8::PageAllocator* platform_allocator =
      v8::internal::GetPlatformPageAllocator();
  FailingPageAllocator failing_allocator(platform_allocator);
  constexpr size_t kReservationSize = NormalPage::kPageSize;

  VirtualMemory reservation(
      platform_allocator, kReservationSize, v8::PageAllocator::AllocationHint(),
      NormalPage::kPageSize, PageAllocator::Permission::kNoAccess);

  base::BoundedPageAllocator bpa(
      &failing_allocator, reservation.address(), kReservationSize,
      NormalPage::kPageSize,
      base::PageInitializationMode::kAllocatedPagesMustBeZeroInitialized,
      base::PageFreeingMode::kMakeInaccessible);

  void* ptr =
      bpa.AllocatePages(nullptr, NormalPage::kPageSize, NormalPage::kPageSize,
                        PageAllocator::Permission::kReadWrite);
  ASSERT_NE(nullptr, ptr);

  EXPECT_DEATH_IF_SUPPORTED(
      {
        failing_allocator.set_fail_decommit_and_permissions(true);
        // DecommitPages() fails here and must trigger an OOM crash.
        bpa.FreePages(ptr, NormalPage::kPageSize);
      },
      "Fatal process out of memory");

  CHECK(bpa.FreePages(ptr, NormalPage::kPageSize));
}

// ASAN isn't configured to return nullptr, so skip all of these tests.
#if !defined(V8_USE_ADDRESS_SANITIZER) && !defined(MEMORY_SANITIZER) && \
    !defined(THREAD_SANITIZER)

// We use |AllocateAtLeast| in the accounting allocator, so we check only that
// we have _at least_ the expected amount of memory allocated.
TEST_F(AllocationTest, AccountingAllocatorCurrentAndMax) {
  v8::internal::AccountingAllocator allocator;
  static constexpr size_t kAllocationSizes[] = {51, 231, 27};
  std::vector<v8::internal::Segment*> segments;
  CHECK_EQ(0, allocator.GetCurrentMemoryUsage());
  CHECK_EQ(0, allocator.GetMaxMemoryUsage());
  size_t expected_current = 0;
  size_t expected_max = 0;
  for (size_t size : kAllocationSizes) {
    segments.push_back(allocator.AllocateSegment(size));
    CHECK_NOT_NULL(segments.back());
    CHECK_LE(size, segments.back()->total_size());
    expected_current += segments.back()->total_size();
    if (expected_current > expected_max) expected_max = expected_current;
    CHECK_EQ(expected_current, allocator.GetCurrentMemoryUsage());
    CHECK_EQ(expected_max, allocator.GetMaxMemoryUsage());
  }
  for (auto* segment : segments) {
    expected_current -= segment->total_size();
    allocator.ReturnSegment(segment);
    CHECK_EQ(expected_current, allocator.GetCurrentMemoryUsage());
  }
  CHECK_EQ(expected_max, allocator.GetMaxMemoryUsage());
  CHECK_EQ(0, allocator.GetCurrentMemoryUsage());
}

#endif  // !defined(V8_USE_ADDRESS_SANITIZER) && !defined(MEMORY_SANITIZER) &&
        // !defined(THREAD_SANITIZER)

namespace {

void* AlwaysFailingMalloc(size_t size) { return nullptr; }

template <typename TMixin>
class WithNoMemoryPoolMixin : public TMixin {
 public:
  WithNoMemoryPoolMixin() {
    v8_flags.memory_pool.Overwrite(false);
    v8_flags.memory_pool_release_on_malloc_failures.Overwrite(true);
  }
};

using AllocationWithoutMemoryPoolTest = v8::WithDefaultPlatformMixin<
    WithNoMemoryPoolMixin<v8::WithSaveFlagsMixin<::testing::Test>>>;

}  // namespace

TEST_F(AllocationWithoutMemoryPoolTest, OnCriticalMemoryPressure) {
  // --no-memory-pool implies --no-memory-pool-release-on-malloc-failures.
  CHECK(!v8_flags.memory_pool);
  CHECK(!v8_flags.memory_pool_release_on_malloc_failures);
  CHECK_NOT_NULL(IsolateGroup::current());
  CHECK_NULL(IsolateGroup::current()->memory_pool());
  // Re-enable after flag implication enforcement to also exercise the null
  // memory_pool() guard (e.g. during single-cage IsolateGroup initialization).
  v8_flags.memory_pool_release_on_malloc_failures.Overwrite(true);
  CHECK_NULL(AllocWithRetry(16, AlwaysFailingMalloc));
}

TEST(AllocationPreInitTest, OnCriticalMemoryPressureWithoutIsolateGroup) {
  SaveFlags save_flags;
  auto platform = v8::platform::NewDefaultPlatform(
      0, v8::platform::IdleTaskSupport::kEnabled);
  V8::InitializePlatformForTesting(platform.get());
  v8_flags.memory_pool_release_on_malloc_failures.Overwrite(true);
  CHECK_NULL(IsolateGroup::current());
  CHECK_NULL(AllocWithRetry(16, AlwaysFailingMalloc));
  v8_flags.freeze_flags_after_init.Overwrite(false);
  v8::V8::Initialize();
  v8::V8::Dispose();
  CHECK_NULL(IsolateGroup::current());
  CHECK_NULL(AllocWithRetry(16, AlwaysFailingMalloc));
  v8::V8::DisposePlatform();
}

}  // namespace allocation_unittest
}  // namespace internal
}  // namespace v8
