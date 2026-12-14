// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/stacks.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "include/v8-array-buffer.h"
#include "include/v8-external.h"
#include "include/v8-function.h"
#include "include/v8-template.h"
#include "src/base/platform/mutex.h"
#include "src/base/platform/platform.h"
#include "src/execution/isolate.h"
#include "src/execution/simulator.h"
#include "src/execution/stack-guard.h"
#include "src/flags/flags.h"
#include "src/utils/allocation.h"
#include "src/wasm/wasm-module-builder.h"
#include "src/wasm/wasm-opcodes.h"
#include "src/zone/accounting-allocator.h"
#include "src/zone/zone.h"
#include "test/common/flag-utils.h"
#include "test/common/wasm/test-signatures.h"
#include "test/unittests/test-utils.h"

namespace v8::internal::wasm {

namespace {

// Decorates the platform page allocator and records which page reservations
// are alive and which have been freed.
class ReservationTrackingPageAllocator : public v8::PageAllocator {
 public:
  explicit ReservationTrackingPageAllocator(v8::PageAllocator* page_allocator)
      : page_allocator_(page_allocator) {}

  size_t AllocatePageSize() override {
    return page_allocator_->AllocatePageSize();
  }
  size_t CommitPageSize() override { return page_allocator_->CommitPageSize(); }
  void SetRandomMmapSeed(int64_t seed) override {
    page_allocator_->SetRandomMmapSeed(seed);
  }
  void* GetRandomMmapAddr() override {
    return page_allocator_->GetRandomMmapAddr();
  }

  void* AllocatePages(void* address, size_t size, size_t alignment,
                      Permission access) override {
    void* result =
        page_allocator_->AllocatePages(address, size, alignment, access);
    if (result != nullptr) {
      base::MutexGuard guard(&mutex_);
      live_[reinterpret_cast<Address>(result)] = size;
    }
    return result;
  }

  bool FreePages(void* address, size_t size) override {
    {
      base::MutexGuard guard(&mutex_);
      auto it = live_.find(reinterpret_cast<Address>(address));
      if (it != live_.end()) {
        // Freeing must cover exactly one whole reservation; this is what the
        // Windows implementation (VirtualFree with MEM_RELEASE) requires.
        CHECK_EQ(it->second, size);
        live_.erase(it);
        freed_.push_back(reinterpret_cast<Address>(address));
      }
    }
    return page_allocator_->FreePages(address, size);
  }

  bool ReleasePages(void* address, size_t size, size_t new_size) override {
    bool result = page_allocator_->ReleasePages(address, size, new_size);
    if (result) {
      base::MutexGuard guard(&mutex_);
      auto it = live_.find(reinterpret_cast<Address>(address));
      if (it != live_.end()) it->second = new_size;
    }
    return result;
  }
  bool SetPermissions(void* address, size_t size, Permission access) override {
    return page_allocator_->SetPermissions(address, size, access);
  }
  bool RecommitPages(void* address, size_t size, Permission access) override {
    return page_allocator_->RecommitPages(address, size, access);
  }
  bool DiscardSystemPages(void* address, size_t size) override {
    return page_allocator_->DiscardSystemPages(address, size);
  }
  bool DecommitPages(void* address, size_t size) override {
    return page_allocator_->DecommitPages(address, size);
  }
  bool SealPages(void* address, size_t size) override {
    return page_allocator_->SealPages(address, size);
  }
  bool ReserveForSharedMemoryMapping(void* address, size_t size) override {
    return page_allocator_->ReserveForSharedMemoryMapping(address, size);
  }
  std::unique_ptr<SharedMemory> AllocateSharedPages(
      size_t size, const void* original_address) override {
    return page_allocator_->AllocateSharedPages(size, original_address);
  }
  bool CanAllocateSharedPages() override {
    return page_allocator_->CanAllocateSharedPages();
  }

  bool IsLive(Address reservation) {
    base::MutexGuard guard(&mutex_);
    return live_.contains(reservation);
  }

  // Returns how often {reservation} was freed. A freed address range can be
  // handed out again by later allocations, so this can be more than one.
  size_t FreeCount(Address reservation) {
    base::MutexGuard guard(&mutex_);
    return std::count(freed_.begin(), freed_.end(), reservation);
  }

 private:
  v8::PageAllocator* const page_allocator_;
  base::Mutex mutex_;
  std::map<Address, size_t> live_;
  std::vector<Address> freed_;
};

// {StackMemory::Grow} expects the thread's stack bounds to already be switched
// to {stack} and installs the new segment's bounds in the Windows TEB. Switch
// to {stack}'s bounds beforehand and restore the central stack bounds after.
class V8_NODISCARD ThreadStackBoundsScope {
 public:
  explicit ThreadStackBoundsScope(StackMemory* stack) {
    stack->SwitchStackBoundsFromCentral();
  }
  ~ThreadStackBoundsScope() { StackMemory::RestoreCentralStackBounds(); }
};

}  // namespace

// Regression tests for https://crbug.com/579560894: destroying a stack must
// return its whole reservation (including the guard pages) to the OS, not
// just decommit it.
class WasmStackMemoryReleaseTest : public TestWithPlatform {
 protected:
  void SetUp() override {
    old_page_allocator_ = SetPlatformPageAllocatorForTesting(&tracker_);
  }
  void TearDown() override {
    v8::PageAllocator* tracker = &tracker_;
    CHECK_EQ(tracker, SetPlatformPageAllocatorForTesting(old_page_allocator_));
  }

  // Returns the start of the reservation of the active segment of {stack}: one
  // guard page below its limit.
  Address ActiveSegmentReservation(const StackMemory& stack) {
    return stack.limit() - tracker_.AllocatePageSize();
  }

  ReservationTrackingPageAllocator tracker_{GetPlatformPageAllocator()};
  v8::PageAllocator* old_page_allocator_ = nullptr;
};

TEST_F(WasmStackMemoryReleaseTest, StackDestruction) {
  std::unique_ptr<StackMemory> stack = StackMemory::New();
  Address reservation = ActiveSegmentReservation(*stack);
  ASSERT_TRUE(tracker_.IsLive(reservation));

  stack.reset();
  EXPECT_EQ(1u, tracker_.FreeCount(reservation));
}

TEST_F(WasmStackMemoryReleaseTest, GrownStackDestruction) {
  // Start with the smallest possible segment so that the stack can grow.
  FlagScope<int> stack_size(&v8_flags.wasm_stack_switching_stack_size, 1);
  std::unique_ptr<StackMemory> stack = StackMemory::New();
  Address first_reservation = ActiveSegmentReservation(*stack);
  bool grew = false;
  {
    ThreadStackBoundsScope thread_stack_bounds(stack.get());
    grew = stack->Grow(stack->base(), KB);
  }
  ASSERT_TRUE(grew);
  Address second_reservation = ActiveSegmentReservation(*stack);
  ASSERT_NE(first_reservation, second_reservation);
  ASSERT_TRUE(tracker_.IsLive(first_reservation));
  ASSERT_TRUE(tracker_.IsLive(second_reservation));

  stack.reset();
  EXPECT_EQ(1u, tracker_.FreeCount(first_reservation));
  EXPECT_EQ(1u, tracker_.FreeCount(second_reservation));
}

TEST_F(WasmStackMemoryReleaseTest, PoolTrimming) {
  FlagScope<int> pool_capacity(&v8_flags.wasm_stack_pool_capacity_mb, 0);
  StackPool pool;
  std::unique_ptr<StackMemory> stack1 = StackMemory::New();
  std::unique_ptr<StackMemory> stack2 = StackMemory::New();
  Address reservation1 = ActiveSegmentReservation(*stack1);
  Address reservation2 = ActiveSegmentReservation(*stack2);
  pool.Add(std::move(stack1));
  pool.Add(std::move(stack2));

  // The pool is over capacity, so this destroys both pooled stacks and
  // allocates a fresh one (which may reuse one of the freed address ranges).
  std::unique_ptr<StackMemory> stack = pool.GetOrAllocate();
  EXPECT_EQ(1u, tracker_.FreeCount(reservation1));
  EXPECT_EQ(1u, tracker_.FreeCount(reservation2));
  EXPECT_EQ(0u, pool.Size());
}

TEST_F(WasmStackMemoryReleaseTest, ReleaseFinishedStacks) {
  StackPool pool;
  std::unique_ptr<StackMemory> stack1 = StackMemory::New();
  std::unique_ptr<StackMemory> stack2 = StackMemory::New();
  Address reservation1 = ActiveSegmentReservation(*stack1);
  Address reservation2 = ActiveSegmentReservation(*stack2);
  pool.Add(std::move(stack1));
  pool.Add(std::move(stack2));

  pool.ReleaseFinishedStacks();
  EXPECT_EQ(1u, tracker_.FreeCount(reservation1));
  EXPECT_EQ(1u, tracker_.FreeCount(reservation2));
}

TEST_F(WasmStackMemoryReleaseTest, PoolDestruction) {
  // This is what happens to the isolate's stack pool on isolate teardown.
  Address reservation1;
  Address reservation2;
  {
    StackPool pool;
    std::unique_ptr<StackMemory> stack1 = StackMemory::New();
    std::unique_ptr<StackMemory> stack2 = StackMemory::New();
    reservation1 = ActiveSegmentReservation(*stack1);
    reservation2 = ActiveSegmentReservation(*stack2);
    pool.Add(std::move(stack1));
    pool.Add(std::move(stack2));
  }
  EXPECT_EQ(1u, tracker_.FreeCount(reservation1));
  EXPECT_EQ(1u, tracker_.FreeCount(reservation2));
}

TEST_F(WasmStackMemoryReleaseTest, PoolGetOrAllocateMinUsableSize) {
  FlagScope<bool> growable(&v8_flags.wasm_growable_stacks, true);
  FlagScope<int> switching_size(&v8_flags.wasm_stack_switching_stack_size, 1);
  FlagScope<int> max_stack_size(&v8_flags.stack_size, 256);

  StackPool pool;
  std::unique_ptr<StackMemory> small_stack = pool.GetOrAllocate();
  ASSERT_NE(nullptr, small_stack);
  size_t small_size = small_stack->allocated_size();
  Address small_reservation = ActiveSegmentReservation(*small_stack);
  pool.Add(std::move(small_stack));

  // Requesting more usable space than the pooled small stack holds allocates a
  // larger initial segment while keeping the small stack in the default pool.
  constexpr size_t kLargeUsable = 128 * KB;
  std::unique_ptr<StackMemory> large_stack = pool.GetOrAllocate(kLargeUsable);
  ASSERT_NE(nullptr, large_stack);
  EXPECT_GT(large_stack->allocated_size(), small_size);
  EXPECT_GE(large_stack->base(),
            reinterpret_cast<Address>(large_stack->jslimit()) + kLargeUsable);
  Address large_reservation = ActiveSegmentReservation(*large_stack);

  // Returning an oversized stack defers its destruction (not freed immediately
  // in Add()) and does not pool it for reuse; the next GetOrAllocate() frees
  // it and still reuses the default-sized stack from freelist_.
  pool.Add(std::move(large_stack));
  EXPECT_EQ(0u, tracker_.FreeCount(large_reservation));
  std::unique_ptr<StackMemory> reused_small = pool.GetOrAllocate();
  ASSERT_NE(nullptr, reused_small);
  EXPECT_EQ(small_reservation, ActiveSegmentReservation(*reused_small));
  EXPECT_EQ(1u, tracker_.FreeCount(large_reservation));
  EXPECT_EQ(0u, pool.Size());

  // ReleaseFinishedStacks() also frees deferred oversized stacks.
  std::unique_ptr<StackMemory> large_stack2 = pool.GetOrAllocate(kLargeUsable);
  ASSERT_NE(nullptr, large_stack2);
  Address large_reservation2 = ActiveSegmentReservation(*large_stack2);
  size_t frees_before = tracker_.FreeCount(large_reservation2);
  pool.Add(std::move(large_stack2));
  EXPECT_EQ(frees_before, tracker_.FreeCount(large_reservation2));
  pool.ReleaseFinishedStacks();
  EXPECT_EQ(frees_before + 1, tracker_.FreeCount(large_reservation2));
  EXPECT_EQ(0u, pool.Size());

  // Requesting more usable space than v8_flags.stack_size allows returns
  // nullptr.
  EXPECT_EQ(nullptr, pool.GetOrAllocate(256 * KB));

  // Without --wasm-growable-stacks, max_size is capped at the default initial
  // size rather than v8_flags.stack_size.
  {
    FlagScope<bool> non_growable(&v8_flags.wasm_growable_stacks, false);
    FlagScope<int> fixed_switching(&v8_flags.wasm_stack_switching_stack_size,
                                   128);
    FlagScope<int> larger_limit(&v8_flags.stack_size, 512);
    StackPool fixed_pool;
    std::unique_ptr<StackMemory> fits = fixed_pool.GetOrAllocate(96 * KB);
    ASSERT_NE(nullptr, fits);
    EXPECT_GE(fits->base(),
              reinterpret_cast<Address>(fits->jslimit()) + 96 * KB);
    EXPECT_EQ(nullptr, fixed_pool.GetOrAllocate(256 * KB));
  }
}

#if !USE_SIMULATOR
using CentralStackBoundsTest = TestWithIsolate;

TEST_F(CentralStackBoundsTest, IsOnCentralStackUsesReservedLimit) {
  base::Stack::StackBounds bounds = base::Stack::GetStackBounds();
  if (bounds.reserved_limit == kNullAddress) {
    GTEST_SKIP() << "Reserved stack limit unavailable on this thread";
  }
  Address stack_start = bounds.start;
  Address reserved_limit = bounds.reserved_limit;

  // Temporarily set V8's stack_size so that stack_start - (stack_size +
  // JSStackLimitMargin) falls below the real reserved stack limit.
  size_t old_stack_size = i_isolate()->stack_size();
  i_isolate()->SetStackSize(stack_start - reserved_limit);

  EXPECT_FALSE(i_isolate()->IsOnCentralStack(reserved_limit));
  EXPECT_FALSE(i_isolate()->IsOnCentralStack(reserved_limit - 1));
  EXPECT_TRUE(i_isolate()->IsOnCentralStack(reserved_limit + 1));
  EXPECT_TRUE(i_isolate()->IsOnCentralStack(stack_start));
  EXPECT_FALSE(i_isolate()->IsOnCentralStack(stack_start + 1));

  i_isolate()->SetStackSize(old_stack_size);
}
#endif  // !USE_SIMULATOR

#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_ARM
namespace {

// Passes a one-shot address hint to the next hint-less reservation.
class HintingPageAllocator : public ReservationTrackingPageAllocator {
 public:
  using ReservationTrackingPageAllocator::ReservationTrackingPageAllocator;
  void set_hint(Address hint) { hint_ = hint; }
  void* AllocatePages(void* address, size_t size, size_t alignment,
                      Permission access) override {
    if (address == nullptr) {
      address = reinterpret_cast<void*>(hint_.exchange(kNullAddress));
    }
    return ReservationTrackingPageAllocator::AllocatePages(address, size,
                                                           alignment, access);
  }

 private:
  std::atomic<Address> hint_{kNullAddress};
};

// Keeps {allocator_} alive past {~WithDefaultPlatformMixin} ({v8::V8::Dispose})
// so pooled {VirtualMemory} reservations freed during teardown (e.g. under
// {--managed-zone-memory} / {--future}) still see a valid {v8::PageAllocator*}.
template <typename TMixin>
class WithHintingPageAllocatorStorageMixin : public TMixin {
 protected:
  std::optional<HintingPageAllocator> allocator_;
};

// Installed before Isolate creation so no background thread races on the
// global page allocator pointer.
template <typename TMixin>
class WithHintingPageAllocatorMixin : public TMixin {
 public:
  WithHintingPageAllocatorMixin() {
    this->allocator_.emplace(GetPlatformPageAllocator());
    old_allocator_ = SetPlatformPageAllocatorForTesting(&*this->allocator_);
  }
  ~WithHintingPageAllocatorMixin() override {
    v8::PageAllocator* expected = &*this->allocator_;
    CHECK_EQ(expected, SetPlatformPageAllocatorForTesting(old_allocator_));
  }

 private:
  v8::PageAllocator* old_allocator_;
};

}  // namespace

// Regression tests for https://crbug.com/587037183: 32-bit large-frame stack
// checks must not wrap when a secondary stack is mapped near address 0 or near
// 2^32.
class WasmStackCheckWraparoundTest
    : public WithContextMixin<WithIsolateScopeMixin<WithIsolateMixin<
          WithHintingPageAllocatorMixin<WithDefaultPlatformMixin<
              WithHintingPageAllocatorStorageMixin<::testing::Test>>>>>> {
 protected:
  enum Boundary { kLow, kHigh };
  // {large} keeps 43 * 1000 f64 values alive across calls (~344 KiB frame in
  // both Liftoff and Turboshaft, exceeding ARM's ~248 KiB low-stack top).
  static constexpr size_t kNumValues = 1000;
  static constexpr size_t kNumCalls = 43;
  static constexpr size_t kFrameSize = kNumCalls * kNumValues * sizeof(double);

  std::unique_ptr<StackMemory> NewBoundaryStack(Boundary boundary) {
    const size_t page = allocator_->AllocatePageSize();
    const size_t reservation =
        RoundUp((v8_flags.wasm_stack_switching_stack_size +
                 StackMemory::JSGrowableStackLimitMarginKB()) *
                    KB,
                page) +
        2 * page;
    for (size_t distance = 64 * KB; distance < kFrameSize;
         distance += 64 * KB) {
      if (boundary == kLow && distance + reservation >= kFrameSize) break;
      allocator_->set_hint(
          boundary == kLow ? distance : uintptr_t{0} - distance - reservation);
      std::unique_ptr<StackMemory> stack = StackMemory::New();
      allocator_->set_hint(kNullAddress);
      const uintptr_t limit = reinterpret_cast<uintptr_t>(stack->jslimit());
      if (boundary == kLow ? stack->base() < kFrameSize
                           : limit + kFrameSize < limit) {
        return stack;
      }
    }
    return nullptr;
  }

  v8::Local<v8::ArrayBuffer> BuildLargeFrameModule() {
    AccountingAllocator allocator;
    Zone zone(&allocator, ZONE_NAME);
    WasmModuleBuilder builder(&zone);

    FunctionSig::Builder produce_sig(&zone, kNumValues, 0);
    FunctionSig::Builder consume_sig(&zone, 0, kNumValues);
    for (size_t i = 0; i < kNumValues; ++i) {
      produce_sig.AddReturn(kWasmF64);
      consume_sig.AddParam(kWasmF64);
    }
    WasmFunctionBuilder* produce = builder.AddFunction(produce_sig.Get());
    for (size_t i = 0; i < kNumValues; ++i) produce->EmitF64Const(1.0);
    produce->Emit(kExprEnd);

    WasmFunctionBuilder* consume = builder.AddFunction(consume_sig.Get());
    consume->Emit(kExprEnd);

    uint32_t table = builder.AddTable(kWasmFuncRef, 2, 2);
    builder.SetIndirectFunction(table, 0, produce->func_index());
    builder.SetIndirectFunction(table, 1, consume->func_index());

    ValueType i32 = kWasmI32;
    FunctionSig sig_v_i(0, 1, &i32);
    WasmFunctionBuilder* large = builder.AddFunction(&sig_v_i);
    large->EmitGetLocal(0);
    large->EmitWithU8(kExprIf, kVoidCode);
    for (size_t c = 0; c < kNumCalls; ++c) {
      large->EmitI32Const(0);
      large->Emit(kExprCallIndirect);
      large->EmitU32V(produce->sig_index());
      large->EmitU32V(table);
    }
    for (size_t c = 0; c < kNumCalls; ++c) {
      large->EmitI32Const(1);
      large->Emit(kExprCallIndirect);
      large->EmitU32V(consume->sig_index());
      large->EmitU32V(table);
    }
    large->Emit(kExprEnd);
    large->Emit(kExprEnd);
    builder.AddExport("large", large);

    ZoneBuffer buffer(&zone);
    builder.WriteTo(&buffer);
    v8::Local<v8::ArrayBuffer> ab =
        v8::ArrayBuffer::New(v8_isolate(), buffer.size());
    std::memcpy(ab->GetBackingStore()->Data(), buffer.begin(), buffer.size());
    return ab;
  }

  void CheckLargeFrame(Boundary boundary, bool liftoff, bool growable = false,
                       int max_stack_size_kb = 500,
                       bool expect_overflow = true) {
    if (v8_flags.jitless || v8_flags.wasm_jitless) GTEST_SKIP();
    if (!liftoff) {
#if !defined(V8_ENABLE_TURBOFAN)
      GTEST_SKIP();
#else
      if (v8_flags.disable_optimizing_compilers) GTEST_SKIP();
#endif
    }
    FlagScope<bool> liftoff_only(&v8_flags.liftoff_only, liftoff);
    FlagScope<bool> liftoff_flag(&v8_flags.liftoff, liftoff);
    FlagScope<bool> lazy_compile(&v8_flags.wasm_lazy_compilation, false);
    FlagScope<bool> tier_up(&v8_flags.wasm_tier_up, false);
    FlagScope<bool> dynamic_tiering(&v8_flags.wasm_dynamic_tiering, false);
    FlagScope<bool> no_stress_switch(&v8_flags.stress_wasm_stack_switching,
                                     false);
    FlagScope<bool> growable_flag(&v8_flags.wasm_growable_stacks, growable);
    FlagScope<int> max_stack_size(&v8_flags.stack_size, max_stack_size_kb);
    FlagScope<int> switching_size(&v8_flags.wasm_stack_switching_stack_size,
                                  16);

    v8_context()
        ->Global()
        ->Set(v8_context(), NewString("bytes"), BuildLargeFrameModule())
        .Check();
    RunJS(
        "const large = WebAssembly.promising(new WebAssembly.Instance("
        "    new WebAssembly.Module(bytes)).exports.large);"
        "let resolved = false;"
        "let error;");

    i_isolate()->stack_pool().ReleaseFinishedStacks();
    std::unique_ptr<StackMemory> stack = NewBoundaryStack(boundary);
    // Assert on standard 4 KiB-page Linux builds so low-address coverage cannot
    // silently skip on CI; high addresses, ASan, Android, and larger pages may
    // not permit mapping in the target boundary range.
#if V8_OS_LINUX && !V8_OS_ANDROID && !defined(ADDRESS_SANITIZER)
    if (boundary == kLow && allocator_->AllocatePageSize() == 4 * KB) {
      ASSERT_NE(nullptr, stack);
    }
#endif
    if (!stack) GTEST_SKIP() << "Boundary address range unavailable";
    i_isolate()->stack_pool().Add(std::move(stack));

    if (expect_overflow) {
      // Without the fix, the stack check wraps and {large(0)} fulfills instead
      // of rejecting with RangeError.
      RunJS("large(0).then(() => resolved = true, e => error = e);");
      v8_isolate()->PerformMicrotaskCheckpoint();
      EXPECT_TRUE(RunJS("error instanceof RangeError")->IsTrue());
    } else {
      // With growable stacks and sufficient headroom, {large(1)} must grow the
      // low segment and write all spilled frame slots without crashing.
      RunJS("large(1).then(() => resolved = true, e => error = e);");
      v8_isolate()->PerformMicrotaskCheckpoint();
      EXPECT_TRUE(RunJS("resolved")->IsTrue());
      EXPECT_TRUE(RunJS("error === undefined")->IsTrue());
    }
  }
};

TEST_F(WasmStackCheckWraparoundTest, LiftoffLowAddress) {
  CheckLargeFrame(kLow, /*liftoff=*/true);
}

TEST_F(WasmStackCheckWraparoundTest, TurboshaftLowAddress) {
  CheckLargeFrame(kLow, /*liftoff=*/false);
}

TEST_F(WasmStackCheckWraparoundTest, LiftoffHighAddress) {
  CheckLargeFrame(kHigh, /*liftoff=*/true);
}

TEST_F(WasmStackCheckWraparoundTest, TurboshaftHighAddress) {
  CheckLargeFrame(kHigh, /*liftoff=*/false);
}

TEST_F(WasmStackCheckWraparoundTest, GrowableLowAddress) {
  // Exercises WasmGrowableStackHasOverflowed (segment growth succeeds).
  CheckLargeFrame(kLow, /*liftoff=*/true, /*growable=*/true,
                  /*max_stack_size_kb=*/500, /*expect_overflow=*/false);
}

TEST_F(WasmStackCheckWraparoundTest, GrowableLowAddressOverflow) {
  // Exercises WasmHasOverflowed fallback when segment growth hits stack_size.
  CheckLargeFrame(kLow, /*liftoff=*/true, /*growable=*/true,
                  /*max_stack_size_kb=*/360, /*expect_overflow=*/true);
}
#endif  // V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_ARM

using CentralStackTest = TestWithIsolate;

TEST_F(CentralStackTest, CentralStackJsLimitMatchesStackGuard) {
  StackMemory* central_stack = i_isolate()->isolate_data()->active_stack();
  EXPECT_TRUE(central_stack->IsCentral());
  EXPECT_EQ(reinterpret_cast<uintptr_t>(central_stack->jslimit()),
            i_isolate()->stack_guard()->real_jslimit());
}

using CentralStackWasmTest = TestWithContext;

// Regression test for https://crbug.com/589824932: Runtime_WasmStackGuard on
// the central stack must check the central stack limit (via StackGuard) rather
// than treating the central stack as a secondary Wasm stack. On simulators,
// StackMemory::jslimit() previously used V8_STACK_LIMIT_MARGIN_KB instead of
// SimulatorStack::JSStackLimitMargin(), causing spurious stack overflows when
// an interrupt triggered WasmStackGuard near real_jslimit.
TEST_F(CentralStackWasmTest, WasmStackGuardWithPendingInterruptNearLimit) {
  if (v8_flags.jitless) return;

  // Build a Wasm module where `main(idx)` calls imported JS `requestInterrupt`
  // and then invokes `callee(0)` via `call_indirect` (preventing inlining).
  // `callee` is non-leaf (contains a conditional call) so neither Liftoff nor
  // Turboshaft eliminates its function-entry stack check, guaranteeing that
  // `callee` enters Runtime_WasmStackGuard directly with the pending interrupt.
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  TestSignatures sigs;
  WasmModuleBuilder builder(&zone);
  uint32_t req_import = builder.AddImport("req", sigs.v_v(), "env");
  ModuleTypeIndex sig_i_i = builder.AddSignature(sigs.i_i(), true);

  WasmFunctionBuilder* callee = builder.AddFunction(sig_i_i);
  callee->EmitCode({kExprLocalGet, 0, kExprIf, kVoidCode, kExprCallFunction,
                    static_cast<uint8_t>(req_import), kExprEnd, kExprI32Const,
                    42, kExprEnd});

  uint32_t table_index = builder.AddTable(kWasmFuncRef, 1, 1);
  uint32_t callee_index = builder.NumImportedFunctions() + callee->func_index();
  builder.SetIndirectFunction(table_index, 0, callee_index);

  WasmFunctionBuilder* main_fn = builder.AddFunction(sig_i_i);
  main_fn->EmitCode({kExprCallFunction, static_cast<uint8_t>(req_import),
                     kExprI32Const, 0, kExprLocalGet, 0, kExprCallIndirect,
                     static_cast<uint8_t>(sig_i_i.index),
                     static_cast<uint8_t>(table_index), kExprEnd});
  builder.AddExport("main", main_fn);

  ZoneBuffer wire_bytes(&zone);
  builder.WriteTo(&wire_bytes);

  v8::Local<v8::ArrayBuffer> ab =
      v8::ArrayBuffer::New(v8_isolate(), wire_bytes.size());
  memcpy(ab->GetBackingStore()->Data(), wire_bytes.begin(), wire_bytes.size());
  CHECK(context()
            ->Global()
            ->Set(context(), NewString("wasmBytes"), ab)
            .FromJust());

  bool should_request_interrupt = false;
  bool interrupted = false;
  struct CallbackState {
    bool* should_request;
    bool* interrupted;
  };
  CallbackState cb_state{&should_request_interrupt, &interrupted};

  v8::Local<v8::FunctionTemplate> req_interrupt = v8::FunctionTemplate::New(
      v8_isolate(),
      [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        CallbackState* state =
            static_cast<CallbackState*>(info.Data().As<v8::External>()->Value(
                v8::kExternalPointerTypeTagDefault));
        if (!*state->should_request) return;
        info.GetIsolate()->RequestInterrupt(
            [](v8::Isolate*, void* data) { *static_cast<bool*>(data) = true; },
            state->interrupted);
      },
      v8::External::New(v8_isolate(), &cb_state,
                        v8::kExternalPointerTypeTagDefault));
  CHECK(context()
            ->Global()
            ->Set(context(), NewString("requestInterrupt"),
                  req_interrupt->GetFunction(context()).ToLocalChecked())
            .FromJust());
  v8::Local<v8::FunctionTemplate> enable_interrupt = v8::FunctionTemplate::New(
      v8_isolate(),
      [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        bool* flag = static_cast<bool*>(info.Data().As<v8::External>()->Value(
            v8::kExternalPointerTypeTagDefault));
        *flag = true;
      },
      v8::External::New(v8_isolate(), &should_request_interrupt,
                        v8::kExternalPointerTypeTagDefault));
  CHECK(context()
            ->Global()
            ->Set(context(), NewString("enableInterrupt"),
                  enable_interrupt->GetFunction(context()).ToLocalChecked())
            .FromJust());

  v8::Local<v8::FunctionTemplate> headroom_bytes = v8::FunctionTemplate::New(
      v8_isolate(), [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        Isolate* isolate = reinterpret_cast<Isolate*>(info.GetIsolate());
        uintptr_t current_sp =
            SimulatorStack::RegisterJSStackComparableAddress(isolate);
        SimulatorStack::UnregisterJSStackComparableAddress(isolate);
        uintptr_t real_jslimit = isolate->stack_guard()->real_jslimit();
        double headroom = current_sp > real_jslimit
                              ? static_cast<double>(current_sp - real_jslimit)
                              : 0.0;
        info.GetReturnValue().Set(headroom);
      });
  CHECK(context()
            ->Global()
            ->Set(context(), NewString("headroomBytes"),
                  headroom_bytes->GetFunction(context()).ToLocalChecked())
            .FromJust());

  v8::TryCatch try_catch(v8_isolate());
  v8::MaybeLocal<v8::Value> maybe_result = TryRunJS(R"(
    const instance = new WebAssembly.Instance(
        new WebAssembly.Module(wasmBytes), {env: {req: requestInterrupt}});
    const main = instance.exports.main;
    main(0);  // Warm up wrappers and Wasm code before descending the stack.

    // Recurse until stack headroom above real_jslimit is <= 12 KB: safely above
    // native/ASan Runtime_WasmStackGuard stack usage, while well below the
    // >= 20 KB simulator limit mismatch that triggered the bug.
    const kTargetHeadroom = 12 * 1024;
    const kFineCheckThreshold = 48 * 1024;
    let lastHeadroom = headroomBytes();
    let depth = 0;
    function recurse(a, b, c, d, e, f) {
      depth++;
      if ((depth & 31) === 0 || lastHeadroom < kFineCheckThreshold) {
        lastHeadroom = headroomBytes();
        if (lastHeadroom <= kTargetHeadroom) {
          if (lastHeadroom <= 0) {
            throw new Error('overshot real_jslimit before calling main');
          }
          enableInterrupt();
          return main(0);
        }
      }
      return recurse(a + 1, b + 1, c + 1, d + 1, e + 1, f + 1);
    }
    recurse(0, 0, 0, 0, 0, 0);
  )");

  ASSERT_FALSE(try_catch.HasCaught())
      << *v8::String::Utf8Value(v8_isolate(), try_catch.Exception());
  EXPECT_TRUE(interrupted);
  EXPECT_EQ(42,
            maybe_result.ToLocalChecked()->Int32Value(context()).FromJust());
}

}  // namespace v8::internal::wasm
