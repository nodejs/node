// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/init/v8.h"

#include <fstream>

#include "include/cppgc/platform.h"
#include "include/v8-sandbox.h"
#include "src/api/api.h"
#include "src/base/abort-mode.h"
#include "src/base/atomicops.h"
#include "src/base/once.h"
#include "src/base/platform/platform.h"
#include "src/base/synchronization-point-support.h"
#include "src/codegen/cpu-features.h"
#include "src/codegen/interface-descriptors.h"
#include "src/common/assert-scope.h"
#include "src/common/code-memory-access.h"
#include "src/debug/debug.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/frames.h"
#include "src/execution/hole-fuzzing.h"
#include "src/execution/isolate.h"
#include "src/execution/simulator.h"
#include "src/flags/flags.h"
#include "src/heap/cppgc-js/cpp-heap.h"
#include "src/heap/local-heap-inl.h"
#include "src/init/bootstrapper.h"
#include "src/libsampler/sampler.h"
#include "src/objects/elements.h"
#include "src/objects/objects-inl.h"
#include "src/profiler/heap-profiler.h"
#include "src/sandbox/hardware-support.h"
#include "src/sandbox/sandbox.h"
#include "src/sandbox/testing.h"
#include "src/snapshot/snapshot.h"
#if defined(V8_USE_PERFETTO)
#include "src/tracing/code-data-source.h"
#endif  // defined(V8_USE_PERFETTO)
#include "src/tracing/trace-event.h"
#include "src/tracing/tracing-category-observer.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/wasm-engine.h"
#endif  // V8_ENABLE_WEBASSEMBLY

#if defined(V8_ENABLE_ETW_STACK_WALKING)
#include "src/diagnostics/etw-jit-win.h"
#endif  // V8_ENABLE_ETW_STACK_WALKING

#if defined(V8_ENABLE_SANDBOX) && defined(V8_ENABLE_MEMORY_CORRUPTION_API)
#include "src/sandbox/external-strings-cage.h"
#endif  // V8_ENABLE_SANDBOX && V8_ENABLE_MEMORY_CORRUPTION_API

namespace v8 {
namespace internal {

// static
v8::Platform* V8::platform_ = nullptr;
const OOMDetails V8::kNoOOMDetails{false, nullptr};
const OOMDetails V8::kHeapOOM{true, nullptr};

namespace {
enum class V8StartupState {
  kIdle,
  kPlatformInitializing,
  kPlatformInitialized,
  kV8Initializing,
  kV8Initialized,
  kV8Disposing,
  kV8Disposed,
  kPlatformDisposing,
  kPlatformDisposed
};

std::atomic<V8StartupState> v8_startup_state_(V8StartupState::kIdle);
AllocateCrashKeyCallback allocate_crash_key_callback_ = nullptr;
SetCrashKeyCallback set_crash_key_callback_ = nullptr;

void AdvanceStartupState(V8StartupState expected_next_state) {
  V8StartupState current_state = v8_startup_state_;
  CHECK_NE(current_state, V8StartupState::kPlatformDisposed);
  V8StartupState next_state =
      static_cast<V8StartupState>(static_cast<int>(current_state) + 1);
  if (next_state != expected_next_state) {
    // Ensure the following order:
    // v8::V8::InitializePlatform(platform);
    // v8::V8::Initialize();
    // v8::Isolate* isolate = v8::Isolate::New(...);
    // ...
    // isolate->Dispose();
    // v8::V8::Dispose();
    // v8::V8::DisposePlatform();
    FATAL("Wrong initialization order: from %d to %d, expected to %d!",
          static_cast<int>(current_state), static_cast<int>(next_state),
          static_cast<int>(expected_next_state));
  }
  if (!v8_startup_state_.compare_exchange_strong(current_state, next_state)) {
    FATAL(
        "Multiple threads are initializating V8 in the wrong order: expected "
        "%d got %d!",
        static_cast<int>(current_state),
        static_cast<int>(v8_startup_state_.load()));
  }
}

}  // namespace

#ifdef V8_USE_EXTERNAL_STARTUP_DATA
V8_DECLARE_ONCE(init_snapshot_once);
#endif

// static
void V8::InitializePlatform(v8::Platform* platform) {
  AdvanceStartupState(V8StartupState::kPlatformInitializing);
  CHECK(!platform_);
  CHECK_NOT_NULL(platform);
  platform_ = platform;
  v8::base::SetPrintStackTrace(platform_->GetStackTracePrinter());
#if defined(V8_USE_PERFETTO)
  // TrackEvent must be registered before TracingCategoryObserver::SetUp().
  if (perfetto::Tracing::IsInitialized()) {
    TrackEvent::Register();
  }
#endif
  v8::tracing::TracingCategoryObserver::SetUp();
#if defined(V8_ENABLE_ETW_STACK_WALKING)
  if (v8_flags.enable_etw_stack_walking ||
      v8_flags.enable_etw_by_custom_filter_only) {
    v8::internal::ETWJITInterface::Register();
  }
#endif  // V8_ENABLE_ETW_STACK_WALKING

  // Initialization needs to happen on platform-level, as this sets up some
  // cppgc internals that are needed to allow gracefully failing during cppgc
  // platform setup.
  CppHeap::InitializeOncePerProcess();

  AdvanceStartupState(V8StartupState::kPlatformInitialized);
}

// static
void V8::InitializePlatformForTesting(v8::Platform* platform) {
  if (v8_startup_state_ != V8StartupState::kIdle) {
    FATAL(
        "The platform was initialized before. Note that running multiple tests "
        "in the same process is not supported.");
  }
  V8::InitializePlatform(platform);
}

namespace {
base::AbortMode ChooseAbortMode() {
  if (v8_flags.sandbox_fuzzing) {
    // In this mode, controlled crashes are harmless. Furthermore, DCHECK
    // failures should be ignored (and execution should continue past them) as
    // they may otherwise hide issues.
    return base::AbortMode::kExitWithFailureAndIgnoreDcheckFailures;
  }
  if (v8_flags.sandbox_testing && !v8_flags.run_as_sandbox_security_poc) {
    // Similar to the above case, but here we want to exit with a status
    // indicating success (e.g. zero on unix). This is useful for example for
    // sandbox regression tests, which should "pass" if they crash in a
    // controlled fashion (e.g. in a SBXCHECK).
    return base::AbortMode::kExitWithSuccessAndIgnoreDcheckFailures;
  }
  if (v8_flags.hole_fuzzing) {
    // Same as --sandbox-fuzzing, but checked after --sandbox-testing so that
    // combining --sandbox-testing --hole-fuzzing preserves exit-0 semantics.
    return base::AbortMode::kExitWithFailureAndIgnoreDcheckFailures;
  }
  if (v8_flags.fuzzing || v8_flags.allow_natives_for_differential_fuzzing ||
      v8_flags.run_as_security_poc || v8_flags.run_as_sandbox_security_poc) {
    // For fuzzing, we want to ignore certain types of crashes that are known
    // to be safe (no security impact), such as OOMs and similar issues.
    return base::AbortMode::kExitIfNoSecurityImpact;
  }
  if (v8_flags.hard_abort) {
    return base::AbortMode::kImmediateCrash;
  }
  return base::AbortMode::kDefault;
}
void ParkLocalHeapDuringSyncPointWait(void (*callback)(void*), void* data) {
  LocalHeap* local_heap = LocalHeap::TryGetCurrent();
  if (local_heap && local_heap->IsRunning()) {
    DCHECK(AllowSafepoints::IsAllowed());
    local_heap->ExecuteWhileParked([callback, data]() { callback(data); });
  } else {
    callback(data);
  }
}
#ifdef V8_ENABLE_TEST_ONLY_SYNC_POINTS
void DeferSyncPointToNextSafepoint(std::string_view sync_point) {
  LocalHeap::Current()->DeferSynchronizationPointToNextSafepoint(sync_point);
}
#endif  // V8_ENABLE_TEST_ONLY_SYNC_POINTS
}  // namespace

void V8::Initialize() {
  AdvanceStartupState(V8StartupState::kV8Initializing);
  CHECK(platform_);

  base::SynchronizationPointSupport::Initialize();
  base::SynchronizationPointSupport::Get()->SetWaitWrapper(
      ParkLocalHeapDuringSyncPointWait);
#ifdef V8_ENABLE_TEST_ONLY_SYNC_POINTS
  base::SynchronizationPointSupport::Get()->SetDeferToSafepointCallback(
      DeferSyncPointToNextSafepoint);
#endif  // V8_ENABLE_TEST_ONLY_SYNC_POINTS

  // Setting `g_abort_mode` needs to happen before `EnforceFlagImplications` so
  // it can apply to flag contradictions.
  base::g_abort_mode = ChooseAbortMode();

  FlagList::EnforceFlagImplications();

  // Initialize the default FlagList::Hash.
  FlagList::Hash();

  // Before initializing internals, freeze the flags such that further changes
  // are not allowed. Global initialization of the Isolate or the WasmEngine
  // already reads flags, so they should not be changed afterwards.
  if (v8_flags.freeze_flags_after_init) FlagList::FreezeFlags();

  // Verify the abort mode was not changed by flag implications.
  DCHECK_EQ(ChooseAbortMode(), base::g_abort_mode);

  if (v8_flags.trace_turbo) {
    // Create an empty file shared by the process (e.g. the wasm engine).
    std::ofstream(Isolate::GetTurboCfgFileName(nullptr).c_str(),
                  std::ios_base::trunc);
  }

  // The --jitless and --interpreted-frames-native-stack flags are incompatible
  // since the latter requires code generation while the former prohibits code
  // generation.
  CHECK(!v8_flags.interpreted_frames_native_stack || !v8_flags.jitless);

  base::OS::Initialize(v8_flags.gc_fake_mmap);

  if (v8_flags.random_seed) {
    GetPlatformPageAllocator()->SetRandomMmapSeed(v8_flags.random_seed);
    GetPlatformVirtualAddressSpace()->SetRandomSeed(v8_flags.random_seed);
  }

  if (v8_flags.print_flag_values) FlagList::PrintValues();

  // Fetch the ThreadIsolatedAllocator once since we need to keep the pointer in
  // protected memory.
  ThreadIsolation::Initialize(
      GetCurrentPlatform()->GetThreadIsolatedAllocator());

#ifdef V8_ENABLE_SANDBOX
  // If enabled, the sandbox must be initialized first.
  Sandbox::InitializeDefaultOncePerProcess(GetCurrentPlatform(),
                                           GetPlatformVirtualAddressSpace());
  CHECK_EQ(kSandboxSize, Sandbox::current()->size());

#ifdef V8_ENABLE_MEMORY_CORRUPTION_API
  ExternalStringsCage::InitializeOncePerProcess();
#endif  // V8_ENABLE_MEMORY_CORRUPTION_API

  // Enable sandbox testing mode if requested.
  //
  // This will install the sandbox crash filter to ignore all crashes that do
  // not represent sandbox violations.
  //
  // Note: this should happen before the Wasm trap handler is installed, so that
  // the wasm trap handler is invoked first (and can handle Wasm OOB accesses),
  // then forwards all "real" crashes to the sandbox crash filter.
  if (v8_flags.sandbox_testing || v8_flags.sandbox_fuzzing) {
    SandboxTesting::Mode mode = v8_flags.sandbox_testing
                                    ? SandboxTesting::Mode::kForTesting
                                    : SandboxTesting::Mode::kForFuzzing;
    SandboxTesting::Enable(mode);
  }
#endif  // V8_ENABLE_SANDBOX

  if (v8_flags.hole_fuzzing) HoleFuzzing::InstallCrashFilter();

#if defined(V8_USE_PERFETTO)
  if (perfetto::Tracing::IsInitialized() && v8_flags.perfetto_code_logger) {
    v8::internal::CodeDataSource::Register();
  }
#endif
  IsolateGroup::InitializeOncePerProcess();
  Isolate::InitializeOncePerProcess();

#if defined(USE_SIMULATOR)
  Simulator::InitializeOncePerProcess();
#endif
  CpuFeatures::Probe(false);
  CHECK_IMPLIES(v8_flags.force_cet_shadow_stack,
                CpuFeatures::SupportsCetSS() && v8_flags.cet_compatible);
  ElementsAccessor::InitializeOncePerProcess();
  Bootstrapper::InitializeOncePerProcess();
  CallDescriptors::InitializeOncePerProcess();

#if V8_ENABLE_WEBASSEMBLY
  wasm::WasmEngine::InitializeOncePerProcess();
#endif  // V8_ENABLE_WEBASSEMBLY

  ExternalReferenceTable::InitializeOncePerIsolateGroup(
      IsolateGroup::current()->external_ref_table());
  AdvanceStartupState(V8StartupState::kV8Initialized);
}

void V8::Dispose() {
  AdvanceStartupState(V8StartupState::kV8Disposing);
  CHECK(platform_);
#if V8_ENABLE_WEBASSEMBLY
  wasm::WasmEngine::GlobalTearDown();
#endif  // V8_ENABLE_WEBASSEMBLY
#if defined(USE_SIMULATOR)
  Simulator::GlobalTearDown();
#endif
  CallDescriptors::TearDown();
  ElementsAccessor::TearDown();
  RegisteredExtension::UnregisterAll();
  FlagList::ReleaseDynamicAllocations();
  IsolateGroup::TearDownOncePerProcess();
#if defined(V8_ENABLE_SANDBOX) && defined(V8_ENABLE_MEMORY_CORRUPTION_API)
  ExternalStringsCage::TearDown();
#endif  // V8_ENABLE_SANDBOX && V8_ENABLE_MEMORY_CORRUPTION_API
  AdvanceStartupState(V8StartupState::kV8Disposed);
}

void V8::DisposePlatform() {
  AdvanceStartupState(V8StartupState::kPlatformDisposing);
  CHECK(platform_);
#if defined(V8_OS_WIN) && defined(V8_ENABLE_ETW_STACK_WALKING)
  if (v8_flags.enable_etw_stack_walking ||
      v8_flags.enable_etw_by_custom_filter_only) {
    v8::internal::ETWJITInterface::Unregister();
  }
#endif
  v8::tracing::TracingCategoryObserver::TearDown();
  v8::base::SetPrintStackTrace(nullptr);

#ifdef V8_ENABLE_SANDBOX
  Sandbox::TearDownDefault();
#endif  // V8_ENABLE_SANDBOX

  platform_ = nullptr;

  ThreadIsolation::TearDown();

  AdvanceStartupState(V8StartupState::kPlatformDisposed);
}

v8::Platform* V8::GetCurrentPlatform() {
  v8::Platform* platform = reinterpret_cast<v8::Platform*>(
      base::Relaxed_Load(reinterpret_cast<base::AtomicWord*>(&platform_)));
  DCHECK(platform);
  return platform;
}

void V8::SetPlatformForTesting(v8::Platform* platform) {
  base::Relaxed_Store(reinterpret_cast<base::AtomicWord*>(&platform_),
                      reinterpret_cast<base::AtomicWord>(platform));
}

void V8::SetSnapshotBlob(StartupData* snapshot_blob) {
#ifdef V8_USE_EXTERNAL_STARTUP_DATA
  base::CallOnce(&init_snapshot_once, &SetSnapshotFromFile, snapshot_blob);
#else
  UNREACHABLE();
#endif
}

// static
void V8::SetCrashKeyCallbacks(AllocateCrashKeyCallback allocate_callback,
                              SetCrashKeyCallback set_callback) {
  CHECK_EQ(allocate_callback != nullptr, set_callback != nullptr);
  allocate_crash_key_callback_ = allocate_callback;
  set_crash_key_callback_ = set_callback;
}

// static
bool V8::HasCrashKeyCallbacks() {
  DCHECK_EQ(allocate_crash_key_callback_ != nullptr,
            set_crash_key_callback_ != nullptr);
  return allocate_crash_key_callback_ != nullptr;
}

// static
CrashKey V8::AllocateCrashKey(const char key[], CrashKeySize size) {
  DCHECK_NOT_NULL(allocate_crash_key_callback_);
#if DEBUG
  // Keys are limited in their length, see
  // crash_reporter::internal::kCrashKeyStorageKeySize in
  // components/crash/core/common/crash_key.h.
  static constexpr size_t kCrashKeyStorageKeySize = 40;
  DCHECK_LT(strlen(key), kCrashKeyStorageKeySize);
#endif  // DEBUG
  return allocate_crash_key_callback_(key, size);
}

// static
CrashKey V8::AddCrashKey(const char key[], CrashKeySize size,
                         std::string_view value) {
  CrashKey crash_key = AllocateCrashKey(key, size);
  SetCrashKey(crash_key, value);
  return crash_key;
}

// static
void V8::SetCrashKey(CrashKey crash_key, std::string_view value) {
  if (!crash_key) return;
  DCHECK_NOT_NULL(set_crash_key_callback_);
  set_crash_key_callback_(crash_key, value);
}
}  // namespace internal

// static
double Platform::SystemClockTimeMillis() {
  return base::OS::TimeCurrentMillis();
}

// static
void SandboxHardwareSupport::InitializeBeforeThreadCreation() {
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  internal::SandboxHardwareSupport::TryActivateBeforeThreadCreation();
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
}

}  // namespace v8
