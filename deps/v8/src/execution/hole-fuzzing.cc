// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/hole-fuzzing.h"

#include "include/v8config.h"  // For V8_OS_LINUX.
#include "src/base/logging.h"

#ifdef V8_OS_LINUX

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <optional>
#include <vector>

#include "src/base/lazy-instance.h"
#include "src/base/macros.h"
#include "src/base/platform/mutex.h"
#include "src/base/platform/yield-processor.h"
#include "src/common/globals.h"
#include "src/execution/isolate.h"
#include "src/handles/handles.h"
#include "src/heap/factory-inl.h"
#include "src/objects/hole.h"
#include "src/objects/object-list-macros.h"
#ifdef V8_ENABLE_SANDBOX
#include "src/sandbox/sandbox-zero-segment.h"
#include "src/sandbox/testing.h"
#endif  // V8_ENABLE_SANDBOX

namespace v8 {
namespace internal {

namespace {

struct HoleRegion {
  const ReadOnlyHeap* ro_heap;
  Address payload;
};

// Use an atomic_flag spinlock rather than base::Mutex because IsHoleAccess runs
// in a signal handler, where absl::Mutex is not async-signal-safe.
class SpinLock {
 public:
  SpinLock() = default;
  SpinLock(const SpinLock&) = delete;
  SpinLock& operator=(const SpinLock&) = delete;

  void Lock() {
    while (flag_.test_and_set()) {
      YIELD_PROCESSOR;
    }
  }
  void Unlock() { flag_.clear(); }
  bool TryLock() V8_WARN_UNUSED_RESULT { return !flag_.test_and_set(); }
  void AssertHeld() const { DCHECK(flag_.test()); }

 private:
  std::atomic_flag flag_;
};

SpinLock g_hole_regions_lock;
using SpinLockGuard = base::LockGuard<SpinLock>;

#if V8_HOST_ARCH_S390X
// On s390x, V8 emits its traps only as the 0x0001 breakpoint instruction, an
// illegal opcode that the kernel reports as SIGILL rather than SIGTRAP.
// This also filters out SIGILLs from genuinely invalid machine code, which
// are real issues, so it must not be reused on platforms where traps arrive
// as SIGTRAP.
constexpr int kTrapSignal = SIGILL;
constexpr char kTrapMessage[] =
    "\nCaught harmless signal (SIGILL). Exiting process...\n";
#else
constexpr int kTrapSignal = SIGTRAP;
constexpr char kTrapMessage[] =
    "\nCaught harmless signal (SIGTRAP). Exiting process...\n";
#endif

bool g_filter_enabled = false;
struct sigaction g_old_segv_handler;
struct sigaction g_old_trap_handler;

std::vector<HoleRegion>& GetHoleRegions() {
  g_hole_regions_lock.AssertHeld();
  static base::LeakyObject<std::vector<HoleRegion>> regions;
  return *regions.get();
}

[[noreturn]] void FilterCrash(const char* message) {
  ssize_t return_val = write(STDERR_FILENO, message, strlen(message));
  USE(return_val);
  // Non-zero, like CHECK failures in this mode: uninteresting sample.
  _exit(-1);
}

// Must be async-signal safe: no malloc, no stdio.
bool IsHoleAccess(Address addr) {
  // Don't block in a signal handler. If the list is being updated (only during
  // isolate setup/teardown), treat the fault as a real crash.
  std::optional<SpinLockGuard> guard =
      SpinLockGuard::TryLock(g_hole_regions_lock);
  if (!guard) return false;
  for (const HoleRegion& region : GetHoleRegions()) {
    if (addr >= region.payload && addr < region.payload + Hole::kPayloadSize) {
      return true;
    }
  }
  return false;
}

// Must be async-signal safe: no malloc, no stdio.
void HoleFuzzingCrashFilter(int signal, siginfo_t* info, void* /*context*/) {
  if (signal == kTrapSignal) {
    FilterCrash(kTrapMessage);
  }
  // Only filter kernel page faults (SEGV_MAPERR / SEGV_ACCERR). SI_KERNEL
  // (non-canonical 64-bit addresses) sets si_addr to nullptr and must not be
  // mistaken for a zero-segment access.
  if (info->si_code == SEGV_MAPERR || info->si_code == SEGV_ACCERR) {
    Address faultaddr = reinterpret_cast<Address>(info->si_addr);
    if (IsHoleAccess(faultaddr)) {
      FilterCrash(
          "\nCaught harmless memory access violation (Hole trap). Exiting "
          "process...\n");
    }
#ifdef V8_ENABLE_SANDBOX
    if (faultaddr < kMinZeroSegmentSize) {
      FilterCrash(
          "\nCaught harmless memory access violation (first 4GB of virtual "
          "address space). Exiting process...\n");
    }
#endif  // V8_ENABLE_SANDBOX
  }

  // Restore all original handlers (including SIGTRAP) before returning so a
  // downstream crash reporter cannot have its own trap swallowed here.
  // Hardware faults re-trigger on return; software signals (si_code <= 0)
  // must be re-raised.
  sigaction(SIGSEGV, &g_old_segv_handler, /*oldact=*/nullptr);
  sigaction(kTrapSignal, &g_old_trap_handler, /*oldact=*/nullptr);
  if (info->si_code <= 0) raise(SIGSEGV);
}

}  // namespace

void HoleFuzzing::InstallCrashFilter() {
#ifdef V8_ENABLE_SANDBOX
  if (SandboxTesting::IsEnabled()) {
    // SandboxTesting's crash filter already handles SIGTRAP, zero-segment
    // accesses, and all in-sandbox SIGSEGVs (including ReadOnlySpace hole
    // payloads).
    return;
  }
#endif  // V8_ENABLE_SANDBOX

  {
    // Create the lazily initialized state outside of the signal handler.
    SpinLockGuard guard(g_hole_regions_lock);
    USE(GetHoleRegions());
  }

  struct sigaction action;
  memset(&action, 0, sizeof(action));
  // Use SA_ONSTACK so stack overflows still forward to handlers like ASan.
  action.sa_flags = SA_SIGINFO | SA_ONSTACK;
  action.sa_sigaction = &HoleFuzzingCrashFilter;
  sigemptyset(&action.sa_mask);
  sigaddset(&action.sa_mask, SIGSEGV);
  sigaddset(&action.sa_mask, kTrapSignal);

  // Query both old handlers before installing the filter so a concurrent fault
  // cannot observe an uninitialized g_old_*_handler.
  CHECK_EQ(sigaction(SIGSEGV, nullptr, &g_old_segv_handler), 0);
  CHECK_EQ(sigaction(kTrapSignal, nullptr, &g_old_trap_handler), 0);
  CHECK_EQ(sigaction(SIGSEGV, &action, nullptr), 0);
  CHECK_EQ(sigaction(kTrapSignal, &action, nullptr), 0);
  g_filter_enabled = true;
}

void HoleFuzzing::RegisterHoles(const ReadOnlyHeap* ro_heap, Isolate* isolate) {
  if (!g_filter_enabled) return;
  Factory* factory = isolate->factory();
  SpinLockGuard guard(g_hole_regions_lock);
  std::vector<HoleRegion>& regions = GetHoleRegions();
  for (const HoleRegion& region : regions) {
    CHECK_NE(region.ro_heap, ro_heap);
  }
#define REGISTER_HOLE(CamelName, snake_name, _) \
  regions.push_back(                            \
      {ro_heap, reinterpret_cast<Address>(&factory->snake_name()->payload_)});
  HOLE_LIST(REGISTER_HOLE)
#undef REGISTER_HOLE
}

void HoleFuzzing::UnregisterHoles(const ReadOnlyHeap* ro_heap) {
  if (!g_filter_enabled) return;
  SpinLockGuard guard(g_hole_regions_lock);
  std::erase_if(GetHoleRegions(), [ro_heap](const HoleRegion& region) {
    return region.ro_heap == ro_heap;
  });
}

}  // namespace internal
}  // namespace v8

#else  // V8_OS_LINUX

namespace v8 {
namespace internal {

void HoleFuzzing::InstallCrashFilter() {
  FATAL("The hole fuzzing crash filter is currently only available on Linux");
}
void HoleFuzzing::RegisterHoles(const ReadOnlyHeap* ro_heap, Isolate* isolate) {
}
void HoleFuzzing::UnregisterHoles(const ReadOnlyHeap* ro_heap) {}

}  // namespace internal
}  // namespace v8

#endif  // V8_OS_LINUX
