// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef ENABLE_VTUNE_JIT_INTERFACE
#include "third_party/vtune/v8-vtune.h"
#endif

#include "include/cppgc/allocation.h"
#include "include/libplatform/libplatform.h"
#include "include/libplatform/v8-tracing.h"
#include "include/v8-data.h"
#include "include/v8-external.h"
#include "include/v8-function.h"
#include "include/v8-initialization.h"
#include "include/v8-isolate.h"
#include "include/v8-json.h"
#include "include/v8-locker.h"
#include "include/v8-platform.h"
#include "include/v8-profiler.h"
#include "include/v8-wasm.h"
#include "src/api/api-inl.h"
#include "src/base/atomicops.h"
#include "src/base/cpu/cpu.h"
#include "src/base/free_deleter.h"
#include "src/base/hashing.h"
#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/platform/memory.h"
#include "src/base/platform/platform.h"
#include "src/base/platform/time.h"
#include "src/base/platform/wrappers.h"
#include "src/base/sanitizer/msan.h"
#include "src/base/strong-alias.h"
#include "src/base/sys-info.h"
#include "src/base/unique-array.h"
#include "src/base/utils/random-number-generator.h"
#include "src/codegen/compilation-cache.h"
#include "src/codegen/compiler.h"
#include "src/compiler-dispatcher/optimizing-compile-dispatcher.h"
#include "src/d8/d8-console.h"
#include "src/d8/d8-platforms.h"
#include "src/d8/d8.h"
#include "src/debug/debug-interface.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/diagnostics/basic-block-profiler.h"
#include "src/execution/execution.h"
#include "src/execution/microtask-queue.h"
#include "src/execution/protectors.h"
#include "src/execution/v8threads.h"
#include "src/execution/vm-state-inl.h"
#include "src/flags/flags.h"
#include "src/handles/maybe-handles.h"
#include "src/heap/parked-scope-inl.h"
#include "src/init/v8.h"
#include "src/interpreter/interpreter.h"
#include "src/logging/counters.h"
#include "src/logging/log-file.h"
#include "src/objects/js-array.h"
#include "src/objects/managed-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/objects.h"
#include "src/parsing/parse-info.h"
#include "src/parsing/parsing.h"
#include "src/parsing/scanner-character-streams.h"
#include "src/profiler/profile-generator.h"
#include "src/runtime/runtime.h"
#include "src/sandbox/trap-fuzzer.h"
#include "src/snapshot/code-serializer.h"
#include "src/snapshot/snapshot.h"
#include "src/strings/owning-external-string-resource.h"
#include "src/tasks/cancelable-task.h"
#include "src/tracing/perfetto-sdk.h"
#include "src/utils/ostreams.h"
#include "src/utils/utils.h"

#ifdef V8_OS_DARWIN
#include <mach/mach.h>
#include <mach/task_policy.h>
#endif

#ifdef V8_ENABLE_MAGLEV
#include "src/maglev/maglev-concurrent-dispatcher.h"
#endif  // V8_ENABLE_MAGLEV

#ifdef V8_ENABLE_SPARKPLUG
#include "src/baseline/baseline-batch-compiler.h"
#endif  // V8_ENABLE_SPARKPLUG

#ifdef V8_ENABLE_PARTITION_ALLOC
#include "third_party/partition_alloc/src/partition_alloc/partition_address_space.h"
#include "third_party/partition_alloc/src/partition_alloc/partition_alloc.h"
#include "third_party/partition_alloc/src/partition_alloc/partition_root.h"
#include "third_party/partition_alloc/src/partition_alloc/shim/allocator_shim_default_dispatch_to_partition_alloc.h"
#if PA_BUILDFLAG(IS_FUCHSIA)
#include <lib/zx/vmar.h>
#endif  // PA_BUILDFLAG(IS_FUCHSIA)
#endif  // V8_ENABLE_PARTITION_ALLOC

#if V8_OS_POSIX
#include <signal.h>
#endif  // V8_OS_POSIX

#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
#include "experimental/d8/mock-dom/mock-dom.h"  // nogncheck
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM

// gn check complains when not using the v8_fuzzilli or v8_redline arg since the
// public dep. is added conditionally
#if defined(V8_REDLINE)
#include "experimental/redline/d8/cov.h"      // nogncheck
#include "experimental/redline/d8/redline.h"  // nogncheck
#elif defined(V8_FUZZILLI)
#include "src/fuzzilli/cov.h"  // nogncheck
#include "src/fuzzilli/fuzzilli.h"
#endif  // defined(V8_REDLINE)

#ifdef V8_INTL_SUPPORT
#include "unicode/locid.h"
#endif  // V8_INTL_SUPPORT

#ifdef V8_OS_LINUX
#include <sys/mman.h>  // For MultiMappedAllocator.
#endif

#if defined(V8_OS_WIN)
#include <windows.h>
#else
#include <unistd.h>
#endif  // defined(V8_OS_WIN)

#if V8_ENABLE_WEBASSEMBLY
#include <set>

#include "src/trap-handler/trap-handler.h"
#include "src/utils/sha-256.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-js.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-result.h"
#include "src/wasm/wasm-serialization.h"
#endif  // V8_ENABLE_WEBASSEMBLY

#ifndef DCHECK
#define DCHECK(condition) assert(condition)
#endif

#ifndef CHECK
#define CHECK(condition) assert(condition)
#endif

namespace v8 {

namespace {

// Set on worker threads to the current Worker instance.
thread_local Worker* current_worker_ = nullptr;

// Modules declared by all bundles executed in the current run. Worker threads
// read this map when importing modules, so accesses need to hold
// bundle_module_files_mutex.
base::LazyMutex bundle_module_files_mutex = LAZY_MUTEX_INITIALIZER;
std::unordered_map<std::string, std::string> bundle_module_files;
// Used for naming anonymous bundle entrypoints. Only accessed on the main
// thread.
int bundle_anon_module_counter = 0;
#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
bool fuzzilli_reprl = true;
#else
bool fuzzilli_reprl = false;
#endif  // defined(V8_FUZZILLI) || defined(V8_REDLINE)

Isolate::CreateParams GetDefaultIsolateCreateParams() {
  Isolate::CreateParams create_params;
  create_params.constraints.ConfigureDefaults(
      base::SysInfo::AmountOfPhysicalMemory(),
      base::SysInfo::AmountOfVirtualMemory());
  create_params.array_buffer_allocator = Shell::array_buffer_allocator;
  return create_params;
}

// ArrayBuffer allocator that never allocates over 10MB.
class MockArrayBufferAllocator : public v8::ArrayBuffer::Allocator {
 public:
  explicit MockArrayBufferAllocator(v8::ArrayBuffer::Allocator* allocator)
      : allocator_(allocator) {}

 protected:
  void* Allocate(size_t length) override {
    return allocator_->Allocate(Adjust(length));
  }

  void* AllocateUninitialized(size_t length) override {
    return allocator_->AllocateUninitialized(Adjust(length));
  }

  void Free(void* data, size_t length) override {
    allocator_->Free(data, Adjust(length));
  }

  PageAllocator* GetPageAllocator() override {
    return allocator_->GetPageAllocator();
  }

 private:
  size_t Adjust(size_t length) {
    const size_t kAllocationLimit = 10 * i::MB;
    return length > kAllocationLimit ? i::AllocatePageSize() : length;
  }

  v8::ArrayBuffer::Allocator* allocator_;
};

// ArrayBuffer allocator that can be equipped with a limit to simulate system
// OOM.
class MockArrayBufferAllocatorWithLimit : public MockArrayBufferAllocator {
 public:
  MockArrayBufferAllocatorWithLimit(v8::ArrayBuffer::Allocator* allocator,
                                    size_t allocation_limit)
      : MockArrayBufferAllocator(allocator),
        limit_(allocation_limit),
        space_left_(allocation_limit) {}

 protected:
  void* Allocate(size_t length) override {
    if (length > space_left_) {
      return nullptr;
    }
    space_left_ -= length;
    return MockArrayBufferAllocator::Allocate(length);
  }

  void* AllocateUninitialized(size_t length) override {
    if (length > space_left_) {
      return nullptr;
    }
    space_left_ -= length;
    return MockArrayBufferAllocator::AllocateUninitialized(length);
  }

  void Free(void* data, size_t length) override {
    space_left_ += length;
    MockArrayBufferAllocator::Free(data, length);
  }

  size_t MaxAllocationSize() const override { return limit_; }

 private:
  size_t limit_;
  std::atomic<size_t> space_left_;
};

#ifdef V8_OS_LINUX

// This is a mock allocator variant that provides a huge virtual allocation
// backed by a small real allocation that is repeatedly mapped. If you create an
// array on memory allocated by this allocator, you will observe that elements
// will alias each other as if their indices were modulo-divided by the real
// allocation length.
// The purpose is to allow stability-testing of huge (typed) arrays without
// actually consuming huge amounts of physical memory.
// This is currently only available on Linux because it relies on {mremap}.
class MultiMappedAllocator : public v8::ArrayBuffer::Allocator {
 public:
  explicit MultiMappedAllocator(v8::ArrayBuffer::Allocator* allocator)
      : allocator_(allocator) {}

 protected:
  void* Allocate(size_t length) override {
    if (length < kChunkSize) {
      return allocator_->Allocate(length);
    }
    // We use mmap, which initializes pages to zero anyway.
    return AllocateUninitialized(length);
  }

  void* AllocateUninitialized(size_t length) override {
    if (length < kChunkSize) {
      return allocator_->AllocateUninitialized(length);
    }
    size_t rounded_length = RoundUp(length, kChunkSize);
    int prot = PROT_READ | PROT_WRITE;
    // We have to specify MAP_SHARED to make {mremap} below do what we want.
    int flags = MAP_SHARED | MAP_ANONYMOUS;
    void* real_alloc = mmap(nullptr, kChunkSize, prot, flags, -1, 0);
    if (reinterpret_cast<intptr_t>(real_alloc) == -1) {
      // If we ran into some limit (physical or virtual memory, or number
      // of mappings, etc), return {nullptr}, which callers can handle.
      if (errno == ENOMEM) {
        return nullptr;
      }
      // Other errors may be bugs which we want to learn about.
      FATAL("mmap (real) failed with error %d: %s", errno, strerror(errno));
    }
#ifdef V8_ENABLE_SANDBOX
    // The backing memory must be allocated inside the sandbox as it will be
    // used for array buffer contents.
    // Here we go into somewhat less-well-defined territory by using the
    // sandbox's virtual address space to essentially just reserve a number of
    // OS pages inside the sandbox, but then using mremap to replace these
    // pages directly afterwards. In practice, this works fine however.
    VirtualAddressSpace* vas = i::Sandbox::current()->address_space();
    i::Address in_sandbox_page_reservation = vas->AllocatePages(
        VirtualAddressSpace::kNoHint, rounded_length,
        vas->allocation_granularity(), PagePermissions::kNoAccess);
    void* virtual_alloc =
        in_sandbox_page_reservation != 0
            ? reinterpret_cast<void*>(in_sandbox_page_reservation)
            : reinterpret_cast<void*>(-1);
#else
    void* virtual_alloc =
        mmap(nullptr, rounded_length, prot, flags | MAP_NORESERVE, -1, 0);
#endif
    if (reinterpret_cast<intptr_t>(virtual_alloc) == -1) {
      if (errno == ENOMEM) {
        // Undo earlier, successful mappings.
        munmap(real_alloc, kChunkSize);
        return nullptr;
      }
      FATAL("mmap (virtual) failed with error %d: %s", errno, strerror(errno));
    }
    i::Address virtual_base = reinterpret_cast<i::Address>(virtual_alloc);
    i::Address virtual_end = virtual_base + rounded_length;
    for (i::Address to_map = virtual_base; to_map < virtual_end;
         to_map += kChunkSize) {
      // Specifying 0 as the "old size" causes the existing map entry to not
      // get deleted, which is important so that we can remap it again in the
      // next iteration of this loop.
      void* result =
          mremap(real_alloc, 0, kChunkSize, MREMAP_MAYMOVE | MREMAP_FIXED,
                 reinterpret_cast<void*>(to_map));
      if (reinterpret_cast<intptr_t>(result) == -1) {
        if (errno == ENOMEM) {
          // Undo earlier, successful mappings.
          munmap(real_alloc, kChunkSize);
#ifdef V8_ENABLE_SANDBOX
          vas->FreePages(in_sandbox_page_reservation, rounded_length);
#else
          munmap(virtual_alloc, rounded_length);
#endif
          return nullptr;
        }
        FATAL("mremap failed with error %d: %s", errno, strerror(errno));
      }
    }
    base::MutexGuard lock_guard(&regions_mutex_);
    regions_[virtual_alloc] = real_alloc;
    return virtual_alloc;
  }

  void Free(void* data, size_t length) override {
    if (length < kChunkSize) {
      allocator_->Free(data, length);
      return;
    }
    base::MutexGuard lock_guard(&regions_mutex_);
    void* real_alloc = regions_[data];
    munmap(real_alloc, kChunkSize);
    size_t rounded_length = RoundUp(length, kChunkSize);
#ifdef V8_ENABLE_SANDBOX
    VirtualAddressSpace* vas = i::Sandbox::current()->address_space();
    vas->FreePages(reinterpret_cast<i::Address>(data), rounded_length);
#else
    munmap(data, rounded_length);
#endif
    regions_.erase(data);
  }

  PageAllocator* GetPageAllocator() override {
    return allocator_->GetPageAllocator();
  }

 private:
  // Aiming for a "Huge Page" (2M on Linux x64) to go easy on the TLB.
  static constexpr size_t kChunkSize = 2 * 1024 * 1024;

  v8::ArrayBuffer::Allocator* allocator_;
  std::unordered_map<void*, void*> regions_;
  base::Mutex regions_mutex_;
};

#endif  // V8_OS_LINUX

v8::Platform* g_default_platform;
std::unique_ptr<v8::Platform> g_platform;



static MaybeLocal<Value> TryGetValue(v8::Isolate* isolate,
                                     Local<Context> context,
                                     Local<v8::Object> object,
                                     const char* property) {
  MaybeLocal<String> v8_str = String::NewFromUtf8(isolate, property);
  if (v8_str.IsEmpty()) return {};
  return object->Get(context, v8_str.ToLocalChecked());
}

i::CppGCManaged<Worker>::Ptr GetWorkerFromInternalField(Isolate* isolate,
                                                        Local<Object> object) {
  if (object->InternalFieldCount() != 1) {
    ThrowError(isolate, "this is not a Worker");
    return {};
  }

  i::DirectHandle<i::Object> handle =
      Utils::OpenDirectHandle(*object->GetInternalField(0));
  if (IsSmi(*handle)) {
    ThrowError(isolate, "Worker is defunct because main thread is terminating");
    return {};
  }
  auto managed = i::Cast<i::CppGCManaged<Worker>>(handle);
  return managed->ptr();
}

base::Thread::Options GetThreadOptions(const char* name) {
  // On some systems (OSX 10.6) the stack size default is 0.5Mb or less
  // which is not enough to parse the big literal expressions used in tests.
  // The stack size should be at least StackGuard::kLimitSize + some
  // OS-specific padding for thread startup code.  2Mbytes seems to be enough.
  return base::Thread::Options(name, 2 * i::MB);
}

}  // namespace

#ifdef V8_ENABLE_SANDBOX
#ifdef V8_ENABLE_PARTITION_ALLOC

class PAInSandboxAllocator final : public v8::Allocator {
 public:
  explicit PAInSandboxAllocator(i::Sandbox* sandbox) {
    const size_t max_pool_size = partition_alloc::internal::
        PartitionAddressSpace::ConfigurablePoolMaxSize();
    const size_t min_pool_size = partition_alloc::internal::
        PartitionAddressSpace::ConfigurablePoolMinSize();
    size_t pool_size = max_pool_size;
    // Try to reserve the maximum size of the pool at first, then keep halving
    // the size on failure until it succeeds.
    uintptr_t pool_base = 0;
    while (!pool_base && pool_size >= min_pool_size) {
      pool_base = sandbox->address_space()->AllocatePages(
          VirtualAddressSpace::kNoHint, pool_size, pool_size,
          v8::PagePermissions::kNoAccess);
      if (!pool_base) {
        pool_size /= 2;
      }
    }
    // The V8 sandbox is guaranteed to be large enough to host the pool.
    CHECK(pool_base);
    // Call PartitionAddressSpace::Init() first just to make sure metadata
    // region start is initialized and the configurable pool allocations do have
    // out-of-line metadata.
    partition_alloc::internal::PartitionAddressSpace::Init();
    partition_alloc::internal::PartitionAddressSpace::InitConfigurablePool({
        .pool_base = pool_base,
        .size = pool_size,
        .pkey = sandbox->address_space()->ActiveMemoryProtectionKey().value_or(
            partition_alloc::internal::kInvalidPkey),
#if PA_BUILDFLAG(IS_FUCHSIA)
        .vmar = zx::unowned_vmar(sandbox->address_space()->GetVmarHandle()),
#endif  // PA_BUILDFLAG(IS_FUCHSIA)
    });

    partition_alloc::PartitionOptions opts;
    opts.backup_ref_ptr = partition_alloc::PartitionOptions::kDisabled;
    opts.use_configurable_pool = partition_alloc::PartitionOptions::kAllowed;
    opts.allow_giga_allocations = partition_alloc::PartitionOptions::kAllowed;
    partition_.init(std::move(opts));

    // Also adjust the limits for dirty bytes and slot span ring size in the
    // ArrayBuffer partition root assuming we are running foregrounded.
    constexpr int kForegroundMaxEmptySlotSpansDirtyBytesShift = 2;
    partition_.root()->AdjustSlotSpanRing(
        partition_alloc::internal::kMaxEmptySlotSpanRingSize,
        kForegroundMaxEmptySlotSpansDirtyBytesShift);
  }

  ~PAInSandboxAllocator() {
    // Intentionally leak pages here. The sandbox is never destroyed in d8.
  }

  PAInSandboxAllocator(const PAInSandboxAllocator&) = delete;
  PAInSandboxAllocator& operator=(const PAInSandboxAllocator&) = delete;

  void* Allocate(size_t size) override {
    constexpr partition_alloc::AllocFlags flags =
        partition_alloc::AllocFlags::kZeroFill |
        partition_alloc::AllocFlags::kReturnNull;
    return AllocateInternal<flags>(size);
  }

  void* AllocateUninitialized(size_t size) override {
    constexpr partition_alloc::AllocFlags flags =
        partition_alloc::AllocFlags::kReturnNull;
    return AllocateInternal<flags>(size);
  }

  void* AllocateUninitializedOrCrash(size_t size) override {
    void* result = AllocateUninitialized(size);
    if (!result) {
      internal::V8::FatalProcessOutOfMemory(
          nullptr, "PAInSandboxAllocator::AllocateUninitializedOrCrash()");
    }
    return result;
  }

  void Free(void* ptr) override {
    partition_.root()->Free<partition_alloc::FreeFlags::kNoMemoryToolOverride>(
        ptr);
  }

 private:
  template <partition_alloc::AllocFlags flags>
  void* AllocateInternal(size_t length) {
    // The V8 sandbox requires all ArrayBuffer backing stores to be allocated
    // inside the sandbox address space. This isn't guaranteed if allocation
    // override hooks (which are e.g. used by GWP-ASan) are enabled or if a
    // memory tool (e.g. ASan) overrides malloc, so disable both.
    constexpr auto new_flags =
        flags | partition_alloc::AllocFlags::kNoOverrideHooks |
        partition_alloc::AllocFlags::kNoMemoryToolOverride |
        partition_alloc::AllocFlags::kAllowGigaAllocations;
    return partition_.root()->Alloc<new_flags>(length, "PAInSandboxAllocator");
  }

  partition_alloc::PartitionAllocator partition_;
};

#endif  // V8_ENABLE_PARTITION_ALLOC
#endif  // V8_ENABLE_SANDBOX

namespace tracing {

namespace {

static constexpr char kIncludedCategoriesParam[] = "included_categories";
static constexpr char kTraceConfigParam[] = "trace_config";

class TraceConfigParser {
 public:
  static void FillTraceConfig(v8::Isolate* isolate,
                              platform::tracing::TraceConfig* trace_config,
                              base::Vector<char> json_str) {
    HandleScope outer_scope(isolate);
    Local<Context> context = Context::New(isolate);
    Context::Scope context_scope(context);
    HandleScope inner_scope(isolate);

    TryCatch try_catch(isolate);
    FillTraceConfigImpl(isolate, context, trace_config, json_str);
    if (try_catch.HasCaught()) {
      printf("Failed to parse trace config.\n\n");
      Shell::ReportException(isolate, try_catch);
      base::OS::ExitProcess(1);
    }
  }

 private:
  static void FillTraceConfigImpl(v8::Isolate* isolate, Local<Context> context,
                                  platform::tracing::TraceConfig* trace_config,
                                  base::Vector<char> json_str) {
    if (json_str.size() > v8::String::kMaxLength) {
      isolate->ThrowError("Trace config is too big.");
      return;
    }
    int length = base::checked_cast<int>(json_str.size());
    Local<String> source = String::NewFromUtf8(isolate, json_str.data(),
                                               NewStringType::kNormal, length)
                               .ToLocalChecked();
    Local<Value> result;
    if (!JSON::Parse(context, source).ToLocal(&result)) return;
    CHECK(result->IsObject());

    Local<v8::Object> trace_config_object = result.As<v8::Object>();
    // Try reading 'trace_config' property from a full chrome trace config.
    // https://chromium.googlesource.com/chromium/src/+/master/docs/memory-infra/memory_infra_startup_tracing.md#the-advanced-way
    Local<Value> maybe_trace_config_object;
    if (TryGetValue(isolate, context, trace_config_object, kTraceConfigParam)
            .ToLocal(&maybe_trace_config_object) &&
        maybe_trace_config_object->IsObject()) {
      trace_config_object = maybe_trace_config_object.As<Object>();
    }

    UpdateIncludedCategoriesList(isolate, context, trace_config_object,
                                 trace_config);
  }

 private:
  static int UpdateIncludedCategoriesList(
      v8::Isolate* isolate, Local<Context> context, Local<v8::Object> object,
      platform::tracing::TraceConfig* trace_config) {
    Local<Value> value;
    if (!TryGetValue(isolate, context, object, kIncludedCategoriesParam)
             .ToLocal(&value)) {
      return 0;
    }
    if (value->IsArray()) {
      Local<Array> v8_array = value.As<Array>();
      for (int i = 0, length = v8_array->Length(); i < length; ++i) {
        Local<Value> v;
        if (!v8_array->Get(context, i).ToLocal(&v)) return 0;
        Local<String> str_val;
        if (!v->ToString(context).ToLocal(&str_val)) return 0;
        String::Utf8Value str(isolate, str_val);
        trace_config->AddIncludedCategory(*str);
      }
      return v8_array->Length();
    }
    return 0;
  }
};

}  // namespace

static platform::tracing::TraceConfig* CreateTraceConfigFromJSON(
    v8::Isolate* isolate, base::Vector<char> json_str) {
  platform::tracing::TraceConfig* trace_config =
      new platform::tracing::TraceConfig();
  TraceConfigParser::FillTraceConfig(isolate, trace_config, json_str);
  return trace_config;
}

}  // namespace tracing

// static variables:
CounterMap* Shell::counter_map_;
base::Mutex Shell::counter_mutex_;
base::OS::MemoryMappedFile* Shell::counters_file_ = nullptr;
CounterCollection Shell::local_counters_;
CounterCollection* Shell::counters_ = &local_counters_;
base::LazyMutex Shell::context_mutex_;
const base::TimeTicks Shell::kInitialTicks = base::TimeTicks::Now();
Global<Function> Shell::stringify_function_;
base::Mutex Shell::profiler_end_callback_lock_;
std::map<Isolate*, std::pair<Global<Function>, Global<Context>>>
    Shell::profiler_end_callback_;
base::LazyMutex Shell::workers_mutex_;
bool Shell::allow_new_workers_ = true;

std::unordered_set<std::shared_ptr<Worker>> Shell::running_workers_;
std::atomic<bool> Shell::script_executed_{false};
std::atomic<bool> Shell::valid_fuzz_script_{false};
base::LazyMutex Shell::cached_code_mutex_;
Shell::CodeCacheMap Shell::cached_code_map_;
std::atomic<int> Shell::unhandled_promise_rejections_{0};
bool Shell::fuzzilli_reprl_failed_ = false;

Global<Context> Shell::evaluation_context_;
ArrayBuffer::Allocator* Shell::array_buffer_allocator;
bool check_d8_flag_contradictions = true;
bool exit_on_flag_contradictions = false;
ShellOptions Shell::options;
base::OnceType Shell::quit_once_ = V8_ONCE_INIT;

ScriptCompiler::CachedData* Shell::LookupCodeCache(Isolate* isolate,
                                                   Local<Value> source,
                                                   ScriptType type) {
  i::ParkedMutexGuard lock_guard(
      reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate(),
      cached_code_mutex_.Pointer());
  CHECK(source->IsString());
  v8::String::Utf8Value source_str(isolate, source);
  DCHECK(*source_str);
  CodeCacheKey key(*source_str, type);
  auto entry = cached_code_map_.find(key);
  if (entry != cached_code_map_.end() && entry->second) {
    int length = entry->second->length;
    uint8_t* cache = new uint8_t[length];
    memcpy(cache, entry->second->data, length);
    ScriptCompiler::CachedData* cached_data = new ScriptCompiler::CachedData(
        cache, length, ScriptCompiler::CachedData::BufferOwned);
    return cached_data;
  }
  return nullptr;
}

void Shell::StoreInCodeCache(Isolate* isolate, Local<Value> source,
                             const ScriptCompiler::CachedData* cache_data,
                             ScriptType type) {
  i::ParkedMutexGuard lock_guard(
      reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate(),
      cached_code_mutex_.Pointer());
  CHECK(source->IsString());
  if (cache_data == nullptr) return;
  v8::String::Utf8Value source_str(isolate, source);
  DCHECK(*source_str);
  int length = cache_data->length;
  uint8_t* cache = new uint8_t[length];
  memcpy(cache, cache_data->data, length);
  CodeCacheKey key(*source_str, type);
  cached_code_map_[key] = std::unique_ptr<ScriptCompiler::CachedData>(
      new ScriptCompiler::CachedData(cache, length,
                                     ScriptCompiler::CachedData::BufferOwned));
}

MaybeLocal<String> CreateStringFromExternalData(Isolate* isolate,
                                                std::string_view source) {
  constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
  if (source.starts_with(kUtf8Bom)) {
    source.remove_prefix(kUtf8Bom.size());
  }
  int size = static_cast<int>(source.size());
  if (i::v8_flags.use_external_strings &&
      i::String::IsAscii(source.data(), size)) {
    String::ExternalOneByteStringResource* resource =
        new i::OwningExternalOneByteStringResource(source);
    return String::NewExternalOneByte(isolate, resource);
  }
  return String::NewFromUtf8(isolate, source.data(), NewStringType::kNormal,
                             size);
}

// Dummy external source stream which returns the whole source in one go.
// TODO(leszeks): Also test chunking the data.
class CompileSourceStream : public v8::ScriptCompiler::ExternalSourceStream {
 public:
  virtual MaybeLocal<String> GetSourceString(Isolate* isolate) = 0;
};

// Dummy external source stream which returns the whole source in one go.
// TODO(leszeks): Also test chunking the data.
class DummySourceStream : public CompileSourceStream {
 public:
  DummySourceStream(Isolate* isolate, Local<String> source)
      : source_(source), done_(false) {
    source_length_ = source->Length();
    source_buffer_ = std::make_unique<uint16_t[]>(source_length_);
    source->Write(isolate, 0, source_length_, source_buffer_.get());
  }

  size_t GetMoreData(const uint8_t** src) override {
    if (done_) {
      return 0;
    }
    *src = reinterpret_cast<uint8_t*>(source_buffer_.release());
    done_ = true;

    return source_length_ * 2;
  }

  MaybeLocal<String> GetSourceString(Isolate* isolate) override {
    return source_;
  }

 private:
  Local<String> source_;
  uint32_t source_length_;
  std::unique_ptr<uint16_t[]> source_buffer_;
  bool done_;
};

class FileSourceStream : public CompileSourceStream {
 public:
  FileSourceStream(Isolate* isolate, const char* filename) {
    file_ = base::Fopen(filename, "rb");
    if (file_ == nullptr) {
      std::ostringstream oss;
      oss << "Error loading file for streaming: " << TruncateForError(filename);
      ThrowError(isolate, oss.view());
    }
  }

  ~FileSourceStream() override {
    if (file_ != nullptr) {
      base::Fclose(file_);
    }
  }

  size_t GetMoreData(const uint8_t** src) override {
    if (file_ == nullptr) return 0;

    auto buffer = std::make_unique<uint8_t[]>(kChunkSize);
    size_t bytes_read = fread(buffer.get(), 1, kChunkSize, file_);
    if (bytes_read == 0) {
      return 0;
    }

    if (data_.size() + bytes_read > size_t{String::kMaxLength}) {
      FATAL("Input file too large (> %d bytes)", String::kMaxLength);
    }
    data_.append(reinterpret_cast<const char*>(buffer.get()), bytes_read);

    *src = buffer.release();
    return bytes_read;
  }

  bool IsValid() const { return file_ != nullptr; }

  MaybeLocal<String> GetSourceString(Isolate* isolate) override {
    return CreateStringFromExternalData(isolate, data_);
  }

 private:
  static constexpr size_t kChunkSize = 4096;
  FILE* file_ = nullptr;
  std::string data_;
};

// Run a ScriptStreamingTask in a separate thread.
class StreamerThread : public v8::base::Thread {
 public:
  static void StartThreadForTaskAndJoin(
      v8::ScriptCompiler::ScriptStreamingTask* task) {
    StreamerThread thread(task);
    CHECK(thread.Start());
    thread.Join();
  }

  explicit StreamerThread(v8::ScriptCompiler::ScriptStreamingTask* task)
      : Thread(Thread::Options()), task_(task) {}

  void Run() override { task_->Run(); }

 private:
  v8::ScriptCompiler::ScriptStreamingTask* task_;
};

namespace {
template <class T>
MaybeLocal<T> CompileStreamed(Local<Context> context,
                              ScriptCompiler::StreamedSource* v8_source,
                              Local<String> full_source_string,
                              const ScriptOrigin& origin) {}

template <>
MaybeLocal<Script> CompileStreamed(Local<Context> context,
                                   ScriptCompiler::StreamedSource* v8_source,
                                   Local<String> full_source_string,
                                   const ScriptOrigin& origin) {
  return ScriptCompiler::Compile(context, v8_source, full_source_string,
                                 origin);
}

template <>
MaybeLocal<Module> CompileStreamed(Local<Context> context,
                                   ScriptCompiler::StreamedSource* v8_source,
                                   Local<String> full_source_string,
                                   const ScriptOrigin& origin) {
  return ScriptCompiler::CompileModule(context, v8_source, full_source_string,
                                       origin);
}

template <class T>
MaybeLocal<T> Compile(Local<Context> context, ScriptCompiler::Source* source,
                      ScriptCompiler::CompileOptions options) {}
template <>
MaybeLocal<Script> Compile(Local<Context> context,
                           ScriptCompiler::Source* source,
                           ScriptCompiler::CompileOptions options) {
  return ScriptCompiler::Compile(context, source, options);
}

template <>
MaybeLocal<Module> Compile(Local<Context> context,
                           ScriptCompiler::Source* source,
                           ScriptCompiler::CompileOptions options) {
  return ScriptCompiler::CompileModule(Isolate::GetCurrent(), source, options);
}

}  // namespace

MaybeLocal<String> Shell::Source::ConvertToString(Isolate* isolate) const {
  if (type_ == Type::kString) {
    return string_;
  }
  DCHECK_EQ(type_, Type::kFile);
  MaybeLocal<String> result = Shell::ReadFile(isolate, filename_);
  if (result.IsEmpty()) {
    i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
    if (i_isolate->has_pending_message()) {
      i_isolate->ReportPendingMessages();
    }
  }
  return result;
}

template <class T>
MaybeLocal<T> Shell::CompileSource(Isolate* isolate, Local<Context> context,
                                   const Source& source,
                                   const ScriptOrigin& origin) {
  if (options.streaming_compile) {
    std::unique_ptr<CompileSourceStream> source_stream;
    v8::ScriptCompiler::StreamedSource::Encoding encoding;

    if (source.type() == Source::Type::kString) {
      source_stream =
          std::make_unique<DummySourceStream>(isolate, source.string());
      encoding = v8::ScriptCompiler::StreamedSource::TWO_BYTE;
    } else {
      DCHECK_EQ(source.type(), Source::Type::kFile);
      auto file_stream =
          std::make_unique<FileSourceStream>(isolate, source.filename());
      if (!file_stream->IsValid()) {
        i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
        if (i_isolate->has_pending_message()) {
          i_isolate->ReportPendingMessages();
        }
        return MaybeLocal<T>();
      }
      source_stream = std::move(file_stream);
      encoding = v8::ScriptCompiler::StreamedSource::UTF8;
    }

    v8::ScriptCompiler::StreamedSource streamed_source(std::move(source_stream),
                                                       encoding);
    std::unique_ptr<v8::ScriptCompiler::ScriptStreamingTask> streaming_task(
        v8::ScriptCompiler::StartStreaming(isolate, &streamed_source,
                                           std::is_same_v<T, Module>
                                               ? v8::ScriptType::kModule
                                               : v8::ScriptType::kClassic));
    if (streaming_task) {
      StreamerThread::StartThreadForTaskAndJoin(streaming_task.get());

      auto* stream = static_cast<CompileSourceStream*>(
          streamed_source.impl()->source_stream.get());
      Local<String> source_string;
      if (!stream->GetSourceString(isolate).ToLocal(&source_string)) {
        return MaybeLocal<T>();
      }
      update_script_size(source_string->Length());
      return CompileStreamed<T>(context, &streamed_source, source_string,
                                origin);
    }
  }

  Local<String> source_string;
  if (!source.ConvertToString(isolate).ToLocal(&source_string)) {
    return MaybeLocal<T>();
  }
  update_script_size(source_string->Length());

  ScriptCompiler::CachedData* cached_code = nullptr;
  if (options.compile_options & ScriptCompiler::kConsumeCodeCache) {
    if constexpr (std::is_same_v<T, Script>) {
      cached_code =
          LookupCodeCache(isolate, source_string, ScriptType::kClassic);
    } else if constexpr (std::is_same_v<T, Module>) {
      cached_code =
          LookupCodeCache(isolate, source_string, ScriptType::kModule);
    }
  }
#ifdef V8_ENABLE_MEMORY_CORRUPTION_API
  // For fuzzer cleanliness place the cache right before a guard page, ignoring
  // small OOB reads.
  std::optional<i::GuardedCodeCacheForTesting> guarded_code;
  if (cached_code) {
    guarded_code.emplace(cached_code->data, cached_code->length);
    delete cached_code;
    cached_code = new ScriptCompiler::CachedData(
        guarded_code->data(), guarded_code->length(),
        ScriptCompiler::CachedData::BufferNotOwned);
  }
#endif  // V8_ENABLE_MEMORY_CORRUPTION_API
  ScriptCompiler::Source script_source(source_string, origin, cached_code);
  MaybeLocal<T> result =
      Compile<T>(context, &script_source,
                 cached_code ? ScriptCompiler::kConsumeCodeCache
                             : ScriptCompiler::kNoCompileOptions);
  if (cached_code) CHECK(!cached_code->rejected);
  return result;
}

namespace {
// For testing.
const int kHostDefinedOptionsLength = 2;
const uint32_t kHostDefinedOptionsMagicConstant = 0xF1F2F3F0;

const char kDataURLPrefix[] = "data:text/javascript,";

std::string ToSTLString(Isolate* isolate, Local<String> v8_str) {
  String::Utf8Value utf8(isolate, v8_str);
  // Should not be able to fail since the input is a String.
  CHECK(*utf8);
  return *utf8;
}

// Per-context Module data, allowing sharing of module maps
// across top-level module loads.
class ModuleEmbedderData {
 private:
  class ModuleGlobalHash {
   public:
    explicit ModuleGlobalHash(Isolate* isolate) : isolate_(isolate) {}
    size_t operator()(const Global<Module>& module) const {
      return module.Get(isolate_)->GetIdentityHash();
    }

   private:
    Isolate* isolate_;
  };

 public:
  static constexpr i::ManagedTypeId kTypeID =
      i::ManagedTypeId::kD8ModuleEmbedderData;

  explicit ModuleEmbedderData(Isolate* isolate)
      : isolate_(isolate),
        module_to_specifier_map(10, ModuleGlobalHash(isolate)) {}

  std::string GetModuleSpecifier(Local<Module> module) {
    Global<Module> global_module(isolate_, module);
    auto specifier_it = module_to_specifier_map.find(global_module);
    CHECK(specifier_it != module_to_specifier_map.end());
    return specifier_it->second;
  }

  Local<Module> GetModule(
      std::pair<std::string, ModuleType> module_specifier_and_type) {
    auto module_it = module_map.find(module_specifier_and_type);
    CHECK(module_it != module_map.end());
    return module_it->second.Get(isolate_);
  }

  Local<Object> GetModuleSource(
      std::pair<std::string, ModuleType> module_specifier_and_type) {
    auto module_source_it = module_source_map.find(module_specifier_and_type);
    CHECK(module_source_it != module_source_map.end());
    return module_source_it->second.Get(isolate_);
  }



  static ModuleType ModuleTypeFromImportSpecifierAndAttributes(
      const std::string& specifier, Local<FixedArray> import_attributes,
      bool hasPositions) {
    Isolate* isolate = Isolate::GetCurrent();
    const int kV8AssertionEntrySize = hasPositions ? 3 : 2;
    for (int i = 0; i < import_attributes->Length();
         i += kV8AssertionEntrySize) {
      Local<String> v8_assertion_key =
          import_attributes->Get(i).As<v8::String>();
      std::string assertion_key = ToSTLString(isolate, v8_assertion_key);

      if (assertion_key == "type") {
        Local<String> v8_assertion_value =
            import_attributes->Get(i + 1).As<String>();
        std::string assertion_value = ToSTLString(isolate, v8_assertion_value);
        if (assertion_value == "json") {
          return ModuleType::kJSON;
        } else if (assertion_value == "text" && i::v8_flags.js_import_text) {
          return ModuleType::kText;
        } else if (assertion_value == "bytes" && i::v8_flags.js_import_bytes) {
          return ModuleType::kBytes;
        } else {
          // JSON, text, bytes, and WebAssembly are currently the only
          // supported non-JS types
          return ModuleType::kInvalid;
        }
      }
    }

    // If no type is asserted, check for the extension. Otherwise default to JS.
    if (specifier.ends_with(".wasm")) {
      return ModuleType::kWebAssembly;
    }
    return ModuleType::kJavaScript;
  }

  Isolate* isolate_;
  // Map from (normalized module specifier, module type) pair to Module.
  std::map<std::pair<std::string, ModuleType>, Global<Module>> module_map;
  // Map from (normalized module specifier, module type) pair to ModuleSource.
  std::map<std::pair<std::string, ModuleType>, Global<Object>>
      module_source_map;
  // Map from Module to its URL as defined in the ScriptOrigin
  std::unordered_map<Global<Module>, std::string, ModuleGlobalHash>
      module_to_specifier_map;

  // Origin location used for resolving modules when referrer is null.
  std::string origin;

  // List of compiled JavaScript modules awaiting code cache production.
  std::vector<std::pair<Global<String>, Global<Module>>>
      modules_pending_code_cache;

  // Modules inserted during the current FetchModuleTree call, for rollback on
  // failure.
  std::vector<decltype(module_map)::iterator> inserted_modules;
};

enum { kModuleEmbedderDataIndex };

i::CppGCManaged<ModuleEmbedderData>::Ptr InitializeModuleEmbedderData(
    Local<Context> context) {
  i::Isolate* i_isolate = i::Isolate::Current();
  const size_t kModuleEmbedderDataEstimate = 4 * 1024;  // module map.
  i::DirectHandle<i::CppGCManaged<ModuleEmbedderData>> module_data_managed =
      i::CppGCManaged<ModuleEmbedderData>::Create(
          i_isolate, kModuleEmbedderDataEstimate,
          std::make_shared<ModuleEmbedderData>(
              reinterpret_cast<v8::Isolate*>(i_isolate)));
  v8::Local<v8::Data> module_data = Utils::ToLocal(module_data_managed);
  context->SetEmbedderDataV3(kModuleEmbedderDataIndex, module_data);
  return module_data_managed->ptr();
}

i::CppGCManaged<ModuleEmbedderData>::Ptr GetModuleDataFromContext(
    Local<Context> context) {
  v8::Local<v8::Data> module_data =
      context->GetEmbedderDataV2(kModuleEmbedderDataIndex);
  i::DirectHandle<i::CppGCManaged<ModuleEmbedderData>> module_data_managed =
      i::Cast<i::CppGCManaged<ModuleEmbedderData>>(
          Utils::OpenDirectHandle<Data, i::Object>(module_data));
  return module_data_managed->ptr();
}

ScriptOrigin CreateScriptOrigin(Isolate* isolate, Local<String> resource_name,
                                v8::ScriptType type) {
  Local<PrimitiveArray> options =
      PrimitiveArray::New(isolate, kHostDefinedOptionsLength);
  options->Set(isolate, 0,
               v8::Uint32::New(isolate, kHostDefinedOptionsMagicConstant));
  options->Set(isolate, 1, resource_name);
  return ScriptOrigin(resource_name, 0, 0, false, -1, Local<Value>(), false,
                      false, type == v8::ScriptType::kModule, options);
}

bool IsValidHostDefinedOptions(Local<Context> context, Local<Data> options,
                               Local<Value> resource_name) {
  if (!options->IsFixedArray()) return false;
  Local<FixedArray> array = options.As<FixedArray>();
  if (array->Length() != kHostDefinedOptionsLength) return false;
  uint32_t magic = 0;
  if (!array->Get(0).As<Value>()->Uint32Value(context).To(&magic)) {
    return false;
  }
  if (magic != kHostDefinedOptionsMagicConstant) return false;
  return array->Get(1).As<String>()->StrictEquals(resource_name);
}

class D8WasmAsyncResolvePromiseTask : public v8::Task {
 public:
  D8WasmAsyncResolvePromiseTask(v8::Isolate* isolate,
                                v8::Local<v8::Context> context,
                                v8::Local<v8::Promise::Resolver> resolver,
                                v8::Local<v8::Value> result,
                                WasmAsyncSuccess success)
      : isolate_(isolate),
        context_(isolate, context),
        resolver_(isolate, resolver),
        result_(isolate, result),
        success_(success) {}

  void Run() override {
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> context = context_.Get(isolate_);
    v8::Context::Scope context_scope(context);
    MicrotasksScope microtasks_scope(context,
                                     MicrotasksScope::kDoNotRunMicrotasks);
    v8::Local<v8::Promise::Resolver> resolver = resolver_.Get(isolate_);
    v8::Local<v8::Value> result = result_.Get(isolate_);

    Maybe<bool> ret = success_ == WasmAsyncSuccess::kSuccess
                          ? resolver->Resolve(context, result)
                          : resolver->Reject(context, result);
    // It's guaranteed that no exceptions will be thrown by these
    // operations, but execution might be terminating.
    CHECK(ret.IsJust() ? ret.FromJust() : isolate_->IsExecutionTerminating());
  }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Context> context_;
  v8::Global<v8::Promise::Resolver> resolver_;
  v8::Global<v8::Value> result_;
  WasmAsyncSuccess success_;
};

void D8WasmAsyncResolvePromiseCallback(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    v8::Local<v8::Promise::Resolver> resolver, v8::Local<v8::Value> result,
    WasmAsyncSuccess success) {
  // We have to resolve the promise in a separate task which is not a cancelable
  // task, to avoid a deadlock when {quit()} is called in the then-handler of
  // the result promise.
  g_platform->GetForegroundTaskRunner(isolate)->PostTask(
      std::make_unique<D8WasmAsyncResolvePromiseTask>(
          isolate, context, resolver, result, success));
}

class V8_NODISCARD RethrowIfNotReportingScope {
 public:
  RethrowIfNotReportingScope(TryCatch* try_catch,
                             Shell::ReportExceptions report_exceptions)
      : try_catch_(try_catch), report_exceptions_(report_exceptions) {}
  ~RethrowIfNotReportingScope() {
    if (report_exceptions_ == Shell::kNoReportExceptions &&
        try_catch_->HasCaught() && !try_catch_->HasTerminated()) {
      try_catch_->ReThrow();
    }
  }

 private:
  TryCatch* try_catch_;
  Shell::ReportExceptions report_exceptions_;
};

}  // namespace

// Executes a source within the current v8 context.
bool Shell::ExecuteSource(Isolate* isolate, const Source& source,
                          Local<String> name,
                          ReportExceptions report_exceptions,
                          Global<Value>* out_result) {
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  if (i_isolate->is_execution_terminating()) return true;

  HandleScope handle_scope(isolate);
  TryCatch try_catch(isolate);
  try_catch.SetVerbose(report_exceptions == kReportExceptions);
  RethrowIfNotReportingScope rethrow_scope(&try_catch, report_exceptions);

  Local<String> source_str;
  if (i::v8_flags.parse_only ||
      options.code_cache_options ==
          ShellOptions::CodeCacheOptions::kProduceCache ||
      options.code_cache_options ==
          ShellOptions::CodeCacheOptions::kProduceCacheAfterExecute) {
    if (!source.ConvertToString(isolate).ToLocal(&source_str)) {
      return false;
    }
  }

  if (i::v8_flags.parse_only) {
    i::VMState<PARSER> state(i_isolate);
    i::DirectHandle<i::String> str = Utils::OpenDirectHandle(*(source_str));

    // Set up ParseInfo.
    i::UnoptimizedCompileState compile_state;
    i::ReusableUnoptimizedCompileState reusable_state(i_isolate);

    i::UnoptimizedCompileFlags flags =
        i::UnoptimizedCompileFlags::ForToplevelCompile(
            i_isolate, true, i::construct_language_mode(i::v8_flags.use_strict),
            i::REPLMode::kNo, ScriptType::kClassic, i::v8_flags.lazy);

    if (options.compile_options & v8::ScriptCompiler::kEagerCompile) {
      flags.set_is_eager(true);
    }

    i::ParseInfo parse_info(i_isolate, flags, &compile_state, &reusable_state);

    i::Handle<i::Script> script = parse_info.CreateScript(
        i_isolate, str, i::kNullMaybeHandle, ScriptOriginOptions());
    if (!i::parsing::ParseProgram(&parse_info, script, i_isolate,
                                  i::parsing::ReportStatisticsMode{true})) {
      parse_info.pending_error_handler()->PrepareErrors(
          i_isolate, parse_info.ast_value_factory());
      parse_info.pending_error_handler()->ReportErrors(i_isolate, script);

      fprintf(stderr, "Failed parsing\n");
      return false;
    }
    return true;
  }

  // Explicitly check for stack overflows. This method can be called
  // recursively, and since we consume quite some stack space for the C++
  // frames, the stack check in the called frame might be too late.
  if (i::StackLimitCheck{i_isolate}.HasOverflowed()) {
    i_isolate->StackOverflow();
    if (report_exceptions == kReportExceptions) {
      i_isolate->ReportPendingMessages();
    }
    return false;
  }

  PerIsolateData* data = PerIsolateData::Get(isolate);
  Local<Context> realm =
      Local<Context>::New(isolate, data->realms_[data->realm_current_].context);
  Context::Scope context_scope(realm);
  Local<Context> context(isolate->GetCurrentContext());
  ScriptOrigin origin = CreateScriptOrigin(isolate, name, ScriptType::kClassic);

  for (int i = 1; i < options.repeat_compile; ++i) {
    HandleScope handle_scope_for_compiling(isolate);
    if (CompileSource<Script>(isolate, context, source, origin).IsEmpty()) {
      return false;
    }
  }
  Local<Script> script;
  if (!CompileSource<Script>(isolate, context, source, origin)
           .ToLocal(&script)) {
    return false;
  }

  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(realm);
  module_data->origin = ToSTLString(isolate, name);

  if (options.code_cache_options ==
      ShellOptions::CodeCacheOptions::kProduceCache) {
    // Serialize and store it in memory for the next execution.
    ScriptCompiler::CachedData* cached_data =
        ScriptCompiler::CreateCodeCache(script->GetUnboundScript());
    StoreInCodeCache(isolate, source_str, cached_data);
    delete cached_data;
  }
  if (options.compile_only) return true;
  if (options.compile_options & ScriptCompiler::kConsumeCodeCache) {
    i::DirectHandle<i::Script> i_script(
        i::Cast<i::Script>(
            Utils::OpenDirectHandle(*script)->shared()->script()),
        i_isolate);
    // TODO(cbruni, chromium:1244145): remove once context-allocated.
    i_script->set_host_defined_options(i::Cast<i::FixedArray>(
        *Utils::OpenDirectHandle(*(origin.GetHostDefinedOptions()))));
  }

  MaybeLocal<Value> maybe_result = script->Run(realm);

  if (options.code_cache_options ==
          ShellOptions::CodeCacheOptions::kProduceCacheAfterExecute &&
      !isolate->IsExecutionTerminating()) {
    // Serialize and store it in memory for the next execution.
    ScriptCompiler::CachedData* cached_data =
        ScriptCompiler::CreateCodeCache(script->GetUnboundScript());
    StoreInCodeCache(isolate, source_str, cached_data);
    delete cached_data;
  }
  data->realm_current_ = data->realm_switch_;

  Local<Value> result;
  if (!maybe_result.ToLocal(&result)) {
    if (try_catch.HasTerminated()) {
      // Re-request terminate execution as it's been cleared, so
      // Shell::FinishExecuting doesn't waste time draining all enqueued tasks
      // and microtasks.
      isolate->TerminateExecution();
      return true;
    }
    DCHECK(try_catch.HasCaught());
    return false;
  } else if (out_result != nullptr) {
    out_result->Reset(isolate, result);
  }

  // It's possible that a FinalizationRegistry cleanup task threw an error.
  return !try_catch.HasCaught();
}

namespace {

bool IsAbsolutePath(const std::string& path) {
#if defined(V8_OS_WIN)
  // This is an incorrect approximation, but should
  // work for all our test-running cases.
  return path.find(":/") == 1 || path.find(":\\") == 1;
#else
  return path[0] == '/';
#endif
}

std::string GetWorkingDirectory() {
#if defined(V8_OS_WIN)
  char system_buffer[MAX_PATH];
  // Unicode paths are unsupported, which is fine as long as
  // the test directory doesn't include any such paths.
  DWORD len = GetCurrentDirectoryA(MAX_PATH, system_buffer);
  CHECK_GT(len, 0);
  return system_buffer;
#else
  char curdir[PATH_MAX];
  CHECK_NOT_NULL(getcwd(curdir, PATH_MAX));
  return curdir;
#endif
}

// Returns the directory part of path, without the trailing '/'.
std::string DirName(const std::string& path) {
  if (!IsAbsolutePath(path)) {
    return GetWorkingDirectory();
  }
  size_t last_slash = path.find_last_of('/');
  DCHECK(last_slash != std::string::npos);
  return path.substr(0, last_slash);
}

// Resolves path to an absolute path if necessary, and does some
// normalization (eliding references to the current directory
// and replacing backslashes with slashes).
std::string NormalizePath(const std::string& path,
                          const std::string& dir_name) {
  DCHECK(!path.starts_with(kDataURLPrefix));
  std::string absolute_path;
  if (IsAbsolutePath(path)) {
    absolute_path = path;
  } else {
    absolute_path = dir_name + '/' + path;
  }
  std::replace(absolute_path.begin(), absolute_path.end(), '\\', '/');
  std::vector<std::string> segments;
  std::istringstream segment_stream(absolute_path);
  std::string segment;
  while (std::getline(segment_stream, segment, '/')) {
    if (segment == "..") {
#if defined(V8_OS_WIN)
      if (segments.size() > 1) segments.pop_back();
#else
      if (!segments.empty()) segments.pop_back();
#endif
    } else if (segment != "" && segment != ".") {
      segments.push_back(segment);
    }
  }
  // Join path segments.
  std::ostringstream os;
#if defined(V8_OS_WIN)
  // The drive letter should be present in an absolute path.
  DCHECK(!segments.empty());
  DCHECK_EQ(2UL, segments[0].size());
  DCHECK_EQ(':', segments[0][1]);
  os << segments[0] << "/";
  if (segments.size() > 2) {
    std::copy(segments.begin() + 1, segments.end() - 1,
              std::ostream_iterator<std::string>(os, "/"));
    os << *segments.rbegin();
  } else if (segments.size() == 2) {
    os << segments[1];
  }
#else
  os << "/";
  if (segments.size() > 1) {
    std::copy(segments.begin(), segments.end() - 1,
              std::ostream_iterator<std::string>(os, "/"));
    os << *segments.rbegin();
  } else if (segments.size() == 1) {
    os << segments[0];
  }
#endif
  return os.str();
}

// Resolves specifier to an absolute path if necessary, and does some
// normalization (eliding references to the current directory
// and replacing backslashes with slashes).
//
// If specifier is a data URL or a regular URL, it is returned unchanged.
std::string NormalizeModuleSpecifier(const std::string& specifier,
                                     const std::string& dir_name) {
  if (specifier.starts_with(kDataURLPrefix) ||
      specifier.starts_with("http://") || specifier.starts_with("https://")) {
    return specifier;
  }
  return NormalizePath(specifier, dir_name);
}

#if V8_ENABLE_WEBASSEMBLY
std::string RemoveExtension(const std::string& file_path) {
  size_t last_slash = file_path.find_last_of("/\\");
  size_t last_dot = file_path.find_last_of('.');

  // Check that the dot is part of the file name.
  if (last_dot != std::string::npos &&
      (last_slash == std::string::npos || last_dot > last_slash)) {
    return file_path.substr(0, last_dot);
  }
  return file_path;  // No extension to remove
}
#endif  // V8_ENABLE_WEBASSEMBLY

MaybeLocal<Module> ResolveModuleCallback(Local<Context> context,
                                         Local<String> specifier,
                                         Local<FixedArray> import_attributes,
                                         Local<Module> referrer) {
  Isolate* isolate = Isolate::GetCurrent();
  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(context);
  std::string referrer_specifier = module_data->GetModuleSpecifier(referrer);

  std::string stl_specifier = ToSTLString(isolate, specifier);
  std::string absolute_path =
      NormalizeModuleSpecifier(stl_specifier, DirName(referrer_specifier));
  ModuleType module_type =
      ModuleEmbedderData::ModuleTypeFromImportSpecifierAndAttributes(
          stl_specifier, import_attributes, true);
  return module_data->GetModule(std::make_pair(absolute_path, module_type));
}

MaybeLocal<Object> ResolveModuleSourceCallback(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  Isolate* isolate = Isolate::GetCurrent();
  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(context);
  std::string referrer_specifier = module_data->GetModuleSpecifier(referrer);

  std::string stl_specifier = ToSTLString(isolate, specifier);
  std::string absolute_path =
      NormalizeModuleSpecifier(stl_specifier, DirName(referrer_specifier));
  ModuleType module_type =
      ModuleEmbedderData::ModuleTypeFromImportSpecifierAndAttributes(
          stl_specifier, import_attributes, true);
  return module_data->GetModuleSource(
      std::make_pair(absolute_path, module_type));
}

}  // anonymous namespace

MaybeLocal<Object> Shell::FetchModuleSource(Local<Module> referrer,
                                            Local<Context> context,
                                            const std::string& module_specifier,
                                            ModuleType module_type) {
  Isolate* isolate = Isolate::GetCurrent();
  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(context);

  // Loading modules is only allowed for local absolute paths.
  if (!IsAbsolutePath(module_specifier)) {
    std::ostringstream msg;
    msg << "d8: Reading module from " << TruncateForError(module_specifier)
        << " is not supported.";
    if (!referrer.IsEmpty()) {
      std::string referrer_specifier =
          module_data->GetModuleSpecifier(referrer);
      msg << "\n    imported by " << referrer_specifier;
    }
    ThrowError(isolate, msg.view());
    return MaybeLocal<Object>();
  }

  std::optional<std::string> file =
      ReadFileData(isolate, module_specifier.c_str());
  if (!file) {
    std::ostringstream msg;
    msg << "d8: Error reading module from "
        << TruncateForError(module_specifier);
    if (!referrer.IsEmpty()) {
      std::string referrer_specifier =
          module_data->GetModuleSpecifier(referrer);
      msg << "\n    imported by " + referrer_specifier;
    }
    ThrowError(isolate, msg.view());
    return MaybeLocal<Object>();
  }

  Local<Object> module_source;
  switch (module_type) {
    case ModuleType::kWebAssembly: {
      if (!v8::WasmModuleObject::Compile(
               isolate, std::span<const uint8_t>(
                            reinterpret_cast<const uint8_t*>(file->data()),
                            file->size()))
               .ToLocal(&module_source)) {
        return MaybeLocal<Object>();
      }
      break;
    }
    default:
      // https://tc39.es/proposal-source-phase-imports/#table-abstract-methods-of-module-records
      // For Module Records that do not have a source representation,
      // GetModuleSource() must always return a throw completion whose [[Value]]
      // is a ReferenceError.
      ThrowException(
          isolate, v8::Exception::SyntaxError(String::NewFromUtf8Literal(
                       isolate, "Module source can not be imported for type")));
      return MaybeLocal<Object>();
  }

  CHECK(
      module_data->module_source_map
          .insert(std::make_pair(std::make_pair(module_specifier, module_type),
                                 Global<Object>(isolate, module_source)))
          .second);
  return module_source;
}

// file_name must be either an absolute path to the filesystem or a data URL.
MaybeLocal<Module> Shell::FetchModuleTree(Local<Module> referrer,
                                          Local<Context> context,
                                          const std::string& module_specifier,
                                          ModuleType module_type) {
  Isolate* isolate = Isolate::GetCurrent();
  if (module_type == ModuleType::kWebAssembly) {
    ThrowError(
        isolate,
        "d8: WebAssembly modules are only supported in source phase imports");
    return MaybeLocal<Module>();
  }
  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(context);
  DCHECK_IMPLIES(referrer.IsEmpty(), module_data->inserted_modules.empty());
  MaybeLocal<String> source_text;
  std::optional<std::string> raw_file;

  bool found_in_bundle = false;
  if (options.bundle) {
    i::ParkedMutexGuard lock_guard(
        reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate(),
        bundle_module_files_mutex.Pointer());
    auto it = bundle_module_files.find(module_specifier);
    if (it != bundle_module_files.end()) {
      source_text = String::NewFromUtf8(isolate, it->second.c_str());
      found_in_bundle = true;
    }
  }

  if (!found_in_bundle) {
    if (module_specifier.starts_with(kDataURLPrefix)) {
      if (module_specifier.length() <= String::kMaxLength) {
        source_text = String::NewFromUtf8(
            isolate, module_specifier.c_str() + strlen(kDataURLPrefix));
      }
    } else if (IsAbsolutePath(module_specifier)) {
      if (module_type == ModuleType::kBytes) {
        raw_file = ReadFileData(isolate, module_specifier.c_str(), false);
      } else {
        source_text = ReadFile(isolate, module_specifier.c_str(), false);
        if (source_text.IsEmpty() && options.fuzzy_module_file_extensions) {
          std::string fallback_file_name = module_specifier + ".js";
          source_text = ReadFile(isolate, fallback_file_name.c_str(), false);
          if (source_text.IsEmpty()) {
            fallback_file_name = module_specifier + ".mjs";
            source_text = ReadFile(isolate, fallback_file_name.c_str());
          }
        }
      }
    } else {
      // Loading modules is only allowed for local absolute paths.
      std::ostringstream msg;
      msg << "d8: Reading module from " << TruncateForError(module_specifier)
          << " is not supported.";
      if (!referrer.IsEmpty()) {
        std::string referrer_specifier =
            module_data->GetModuleSpecifier(referrer);
        msg << "\n    imported by " << referrer_specifier;
      }
      ThrowError(isolate, msg.view());
      return MaybeLocal<Module>();
    }
  }

  Local<String> resource_name;
  if ((module_type == ModuleType::kBytes && !raw_file) ||
      (module_type != ModuleType::kBytes && source_text.IsEmpty()) ||
      !String::NewFromUtf8(isolate, module_specifier.c_str())
           .ToLocal(&resource_name)) {
    std::ostringstream msg;
    msg << "d8: Error reading module from "
        << TruncateForError(module_specifier);
    if (!referrer.IsEmpty()) {
      std::string referrer_specifier =
          module_data->GetModuleSpecifier(referrer);
      msg << "\n    imported by " + referrer_specifier;
    }
    ThrowError(isolate, msg.view());
    return MaybeLocal<Module>();
  }

  ScriptOrigin origin =
      CreateScriptOrigin(isolate, resource_name, ScriptType::kModule);

  Local<Module> module;
  if (module_type == ModuleType::kJavaScript) {
    ScriptCompiler::Source source(source_text.ToLocalChecked(), origin);
    if (!CompileSource<Module>(isolate, context,
                               Source::FromString(source_text.ToLocalChecked()),
                               origin)
             .ToLocal(&module)) {
      return MaybeLocal<Module>();
    }
    if (options.code_cache_options ==
        ShellOptions::CodeCacheOptions::kProduceCache) {
      ScriptCompiler::CachedData* cached_data =
          ScriptCompiler::CreateCodeCache(module->GetUnboundModuleScript());
      StoreInCodeCache(isolate, source_text.ToLocalChecked(), cached_data,
                       ScriptType::kModule);
      delete cached_data;
    } else if (options.code_cache_options ==
               ShellOptions::CodeCacheOptions::kProduceCacheAfterExecute) {
      module_data->modules_pending_code_cache.emplace_back(
          Global<String>(isolate, source_text.ToLocalChecked()),
          Global<Module>(isolate, module));
    }
  } else if (module_type == ModuleType::kJSON) {
    Local<Value> parsed_json;
    if (!v8::JSON::Parse(context, source_text.ToLocalChecked())
             .ToLocal(&parsed_json)) {
      return MaybeLocal<Module>();
    }

    auto export_names = std::to_array<Local<String>>(
        {String::NewFromUtf8(isolate, "default").ToLocalChecked()});

    module = v8::Module::CreateSyntheticModule(
        isolate, resource_name, export_names, Shell::JSONModuleEvaluationSteps,
        parsed_json);
  } else if (module_type == ModuleType::kText) {
    auto export_names = std::to_array<Local<String>>(
        {String::NewFromUtf8(isolate, "default").ToLocalChecked()});

    module = v8::Module::CreateSyntheticModule(
        isolate, resource_name, export_names, Shell::TextModuleEvaluationSteps,
        source_text.ToLocalChecked());
  } else if (module_type == ModuleType::kBytes) {
    CHECK(raw_file.has_value());
    Local<v8::ArrayBuffer> buffer =
        v8::ArrayBuffer::New(isolate, raw_file->size());
    if (!raw_file->empty()) {
      memcpy(buffer->GetBackingStore()->Data(), raw_file->data(),
             raw_file->size());
    }
    i::DirectHandle<i::JSArrayBuffer> i_buffer =
        Utils::OpenDirectHandle(*buffer);
    i_buffer->MakeImmutable(reinterpret_cast<i::Isolate*>(isolate));
    Local<v8::Uint8Array> uint8_array =
        v8::Uint8Array::New(buffer, 0, raw_file->size());

    auto export_names = std::to_array<Local<String>>(
        {String::NewFromUtf8(isolate, "default").ToLocalChecked()});

    module = v8::Module::CreateSyntheticModule(
        isolate, resource_name, export_names, Shell::BytesModuleEvaluationSteps,
        uint8_array);
  } else {
    UNREACHABLE();
  }

  auto module_map_inserted = module_data->module_map.insert(
      std::make_pair(std::make_pair(module_specifier, module_type),
                     Global<Module>(isolate, module)));
  CHECK(module_map_inserted.second);
  module_data->inserted_modules.push_back(module_map_inserted.first);

  auto module_to_specifier_map_inserted =
      module_data->module_to_specifier_map.insert(
          std::make_pair(Global<Module>(isolate, module), module_specifier));
  CHECK(module_to_specifier_map_inserted.second);

  std::string dir_name = DirName(module_specifier);

  MaybeLocal<Module> result(module);

  Local<FixedArray> module_requests = module->GetModuleRequests();
  for (int i = 0, length = module_requests->Length(); i < length; ++i) {
    Local<ModuleRequest> module_request =
        module_requests->Get(i).As<ModuleRequest>();
    std::string specifier =
        ToSTLString(isolate, module_request->GetSpecifier());
    std::string normalized_specifier =
        NormalizeModuleSpecifier(specifier, dir_name);
    Local<FixedArray> import_attributes = module_request->GetImportAttributes();
    ModuleType request_module_type =
        ModuleEmbedderData::ModuleTypeFromImportSpecifierAndAttributes(
            normalized_specifier, import_attributes, true);

    if (request_module_type == ModuleType::kInvalid) {
      ThrowError(isolate, "Invalid module type was asserted");
      result = {};
      break;
    }

    if (module_request->GetPhase() == ModuleImportPhase::kSource) {
      if (module_data->module_source_map.count(
              std::make_pair(normalized_specifier, request_module_type))) {
        continue;
      }

      if (FetchModuleSource(module, context, normalized_specifier,
                            request_module_type)
              .IsEmpty()) {
        result = {};
        break;
      }
    } else {
      if (module_data->module_map.count(
              std::make_pair(normalized_specifier, request_module_type))) {
        continue;
      }

      if (FetchModuleTree(module, context, normalized_specifier,
                          request_module_type)
              .IsEmpty()) {
        result = {};
        break;
      }
    }
  }

  if (referrer.IsEmpty()) {
    if (result.IsEmpty()) {
      for (auto it : module_data->inserted_modules) {
        module_data->module_to_specifier_map.erase(it->second);
        module_data->module_map.erase(it);
      }
    }
    module_data->inserted_modules.clear();
  }

  return result;
}

MaybeLocal<Promise> Shell::JSONModuleEvaluationSteps(Local<Context> context,
                                                     Local<Module> module) {
  Isolate* isolate = Isolate::GetCurrent();

  Local<Value> json_value =
      module->GetSyntheticModuleHostDefinedOptions().As<Value>();

  TryCatch try_catch(isolate);
  Maybe<bool> result = module->SetSyntheticModuleExport(
      isolate,
      String::NewFromUtf8Literal(isolate, "default",
                                 NewStringType::kInternalized),
      json_value);

  // Setting the default export should never fail.
  CHECK(!try_catch.HasCaught());
  CHECK(!result.IsNothing() && result.FromJust());

  Local<Promise::Resolver> resolver =
      Promise::Resolver::New(context).ToLocalChecked();
  resolver->Resolve(context, Undefined(isolate)).ToChecked();
  return resolver->GetPromise();
}

MaybeLocal<Promise> Shell::TextModuleEvaluationSteps(Local<Context> context,
                                                     Local<Module> module) {
  Isolate* isolate = Isolate::GetCurrent();

  Local<Value> text_value =
      module->GetSyntheticModuleHostDefinedOptions().As<Value>();

  TryCatch try_catch(isolate);
  Maybe<bool> result = module->SetSyntheticModuleExport(
      isolate,
      String::NewFromUtf8Literal(isolate, "default",
                                 NewStringType::kInternalized),
      text_value);

  // Setting the default export should never fail.
  CHECK(!try_catch.HasCaught());
  CHECK(!result.IsNothing() && result.FromJust());

  Local<Promise::Resolver> resolver =
      Promise::Resolver::New(context).ToLocalChecked();
  resolver->Resolve(context, Undefined(isolate)).ToChecked();
  return resolver->GetPromise();
}

MaybeLocal<Promise> Shell::BytesModuleEvaluationSteps(Local<Context> context,
                                                      Local<Module> module) {
  Isolate* isolate = Isolate::GetCurrent();

  Local<Value> bytes_value =
      module->GetSyntheticModuleHostDefinedOptions().As<Value>();

  TryCatch try_catch(isolate);
  Maybe<bool> result = module->SetSyntheticModuleExport(
      isolate,
      String::NewFromUtf8Literal(isolate, "default",
                                 NewStringType::kInternalized),
      bytes_value);

  // Setting the default export should never fail.
  CHECK(!try_catch.HasCaught());
  CHECK(!result.IsNothing() && result.FromJust());

  Local<Promise::Resolver> resolver =
      Promise::Resolver::New(context).ToLocalChecked();
  resolver->Resolve(context, Undefined(isolate)).ToChecked();
  return resolver->GetPromise();
}

struct DynamicImportData {
  DynamicImportData(Isolate* isolate_, Local<Context> context_,
                    Local<Value> referrer_, Local<String> specifier_,
                    ModuleImportPhase phase_,
                    Local<FixedArray> import_attributes_,
                    Local<Promise::Resolver> resolver_)
      : isolate(isolate_), phase(phase_) {
    context.Reset(isolate, context_);
    referrer.Reset(isolate, referrer_);
    specifier.Reset(isolate, specifier_);
    import_attributes.Reset(isolate, import_attributes_);
    resolver.Reset(isolate, resolver_);
  }

  Isolate* isolate;
  // The initiating context. It can be the Realm created by d8, or the context
  // created by ShadowRealm built-in.
  Global<Context> context;
  Global<Value> referrer;
  Global<String> specifier;
  ModuleImportPhase phase;
  Global<FixedArray> import_attributes;
  Global<Promise::Resolver> resolver;
};

namespace {

enum ModuleResolutionDataIndex : uint32_t {
  kResolver = 0,
  kNamespaceOrSource = 1,
};

}  // namespace

void Shell::ModuleResolutionSuccessCallback(
    const FunctionCallbackInfo<Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate(info.GetIsolate());
  HandleScope handle_scope(isolate);
  Local<Array> module_resolution_data(info.Data().As<Value>().As<Array>());
  Local<Context> context(isolate->GetCurrentContext());

  Local<Promise::Resolver> resolver(
      module_resolution_data->Get(context, ModuleResolutionDataIndex::kResolver)
          .ToLocalChecked()
          .As<Promise::Resolver>());
  Local<Value> namespace_or_source(
      module_resolution_data
          ->Get(context, ModuleResolutionDataIndex::kNamespaceOrSource)
          .ToLocalChecked());

  PerIsolateData* data = PerIsolateData::Get(isolate);
  Local<Context> realm =
      data->realms_[data->realm_current_].context.Get(isolate);
  Context::Scope context_scope(realm);

  resolver->Resolve(realm, namespace_or_source).ToChecked();
}

void Shell::ModuleResolutionFailureCallback(
    const FunctionCallbackInfo<Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate(info.GetIsolate());
  HandleScope handle_scope(isolate);
  Local<Array> module_resolution_data(info.Data().As<Value>().As<Array>());
  Local<Context> context(isolate->GetCurrentContext());

  Local<Promise::Resolver> resolver(
      module_resolution_data->Get(context, ModuleResolutionDataIndex::kResolver)
          .ToLocalChecked()
          .As<Promise::Resolver>());

  PerIsolateData* data = PerIsolateData::Get(isolate);
  Local<Context> realm =
      data->realms_[data->realm_current_].context.Get(isolate);
  Context::Scope context_scope(realm);

  DCHECK_EQ(info.Length(), 1);
  resolver->Reject(realm, info[0]).ToChecked();
}

MaybeLocal<Promise> Shell::HostImportModuleDynamically(
    Local<Context> context, Local<Data> host_defined_options,
    Local<Value> resource_name, Local<String> specifier,
    Local<FixedArray> import_attributes) {
  return HostImportModuleWithPhaseDynamically(
      context, host_defined_options, resource_name, specifier,
      ModuleImportPhase::kEvaluation, import_attributes);
}

MaybeLocal<Promise> Shell::HostImportModuleWithPhaseDynamically(
    Local<Context> context, Local<Data> host_defined_options,
    Local<Value> resource_name, Local<String> specifier,
    ModuleImportPhase phase, Local<FixedArray> import_attributes) {
  Isolate* isolate = Isolate::GetCurrent();

  MaybeLocal<Promise::Resolver> maybe_resolver =
      Promise::Resolver::New(context);
  Local<Promise::Resolver> resolver;
  if (!maybe_resolver.ToLocal(&resolver)) return MaybeLocal<Promise>();

  if (!resource_name->IsNull() &&
      !IsValidHostDefinedOptions(context, host_defined_options,
                                 resource_name)) {
    resolver
        ->Reject(context, v8::Exception::TypeError(String::NewFromUtf8Literal(
                              isolate, "Invalid host defined options")))
        .ToChecked();
    return resolver->GetPromise();
  }

  v8::MicrotaskQueue* microtask_queue = context->GetMicrotaskQueue();
  if (!microtask_queue) {
    // The context is detached, so we reject the import.
    resolver
        ->Reject(context,
                 v8::Exception::Error(String::NewFromUtf8Literal(
                     isolate, "Cannot import module from an inactive context")))
        .ToChecked();
    return resolver->GetPromise();
  }

  DynamicImportData* data =
      new DynamicImportData(isolate, context, resource_name, specifier, phase,
                            import_attributes, resolver);
  PerIsolateData::Get(isolate)->AddDynamicImportData(data);
  microtask_queue->EnqueueMicrotask(
      isolate, Shell::DoHostImportModuleDynamically,
      External::New(isolate, data, v8::kExternalPointerTypeTagDefault));

  return resolver->GetPromise();
}

void Shell::HostInitializeImportMetaObject(Local<Context> context,
                                           Local<Module> module,
                                           Local<Object> meta) {
  Isolate* isolate = Isolate::GetCurrent();
  HandleScope handle_scope(isolate);

  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(context);
  std::string specifier = module_data->GetModuleSpecifier(module);

  Local<String> url_key =
      String::NewFromUtf8Literal(isolate, "url", NewStringType::kInternalized);
  Local<String> url =
      String::NewFromUtf8(isolate, specifier.c_str()).ToLocalChecked();
  meta->CreateDataProperty(context, url_key, url).ToChecked();
}

MaybeLocal<Context> Shell::HostCreateShadowRealmContext(
    Local<Context> initiator_context) {
  Isolate* isolate = Isolate::GetCurrent();
  Local<Context> context = v8::Context::New(isolate);
  if (context.IsEmpty()) {
    ThrowError(isolate, "Failed to create ShadowRealm context");
    return MaybeLocal<Context>();
  }
  i::CppGCManaged<ModuleEmbedderData>::Ptr shadow_realm_data =
      InitializeModuleEmbedderData(context);
  i::CppGCManaged<ModuleEmbedderData>::Ptr initiator_data =
      GetModuleDataFromContext(initiator_context);

  // ShadowRealms are synchronously accessible and are always in the same origin
  // as the initiator context.
  context->SetSecurityToken(initiator_context->GetSecurityToken());
  shadow_realm_data->origin = initiator_data->origin;

  return context;
}

namespace {
void RejectPromiseIfExecutionIsNotTerminating(Isolate* isolate,
                                              Local<Context> realm,
                                              Local<Promise::Resolver> resolver,
                                              const TryCatch& try_catch) {
  CHECK(try_catch.HasCaught());
  if (isolate->IsExecutionTerminating()) {
    Shell::ReportException(isolate, try_catch);
    // Re-request terminate execution as it's been cleared, so
    // Shell::FinishExecuting doesn't waste time draining all enqueued tasks
    // and microtasks.
    isolate->TerminateExecution();
  } else {
    resolver->Reject(realm, try_catch.Exception()).ToChecked();
  }
}

Maybe<bool> ChainDynamicImportPromise(Isolate* isolate, Local<Context> realm,
                                      v8::Local<v8::Promise::Resolver> resolver,
                                      Local<Promise> result_promise,
                                      Local<Value> namespace_or_source) {
  Local<Array> module_resolution_data = v8::Array::New(isolate);
  if (module_resolution_data->SetPrototype(realm, v8::Null(isolate))
          .IsNothing()) {
    return Nothing<bool>();
  }
  if (module_resolution_data
          ->Set(realm, ModuleResolutionDataIndex::kResolver, resolver)
          .IsNothing()) {
    return Nothing<bool>();
  }
  if (module_resolution_data
          ->Set(realm, ModuleResolutionDataIndex::kNamespaceOrSource,
                namespace_or_source)
          .IsNothing()) {
    return Nothing<bool>();
  }
  Local<Function> callback_success;
  if (!Function::New(realm, Shell::ModuleResolutionSuccessCallback,
                     module_resolution_data)
           .ToLocal(&callback_success)) {
    return Nothing<bool>();
  }

  Local<Function> callback_failure;
  if (!Function::New(realm, Shell::ModuleResolutionFailureCallback,
                     module_resolution_data)
           .ToLocal(&callback_failure)) {
    return Nothing<bool>();
  }
  if (result_promise->Then(realm, callback_success, callback_failure)
          .IsEmpty()) {
    return Nothing<bool>();
  }
  return Just(true);
}
}  // namespace

void Shell::DoHostImportModuleDynamically(v8::Local<v8::Data> data) {
  Isolate* current_isolate = reinterpret_cast<Isolate*>(i::Isolate::Current());
  void* raw_data =
      data.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault);
  DynamicImportData* import_data =
      PerIsolateData::Get(current_isolate)->LookupImportData(raw_data);
  CHECK_EQ(current_isolate, import_data->isolate);

  Isolate* isolate(import_data->isolate);
  Global<Context> global_realm;
  Global<Promise::Resolver> global_resolver;
  Global<Promise> global_result_promise;
  Global<Value> global_namespace_or_source;

  TryCatch try_catch(isolate);
  try_catch.SetVerbose(true);

  {
    HandleScope handle_scope(isolate);
    Local<Context> realm = import_data->context.Get(isolate);
    Local<Value> referrer = import_data->referrer.Get(isolate);
    Local<String> v8_specifier = import_data->specifier.Get(isolate);
    ModuleImportPhase phase = import_data->phase;
    Local<FixedArray> import_attributes =
        import_data->import_attributes.Get(isolate);
    Local<Promise::Resolver> resolver = import_data->resolver.Get(isolate);

    global_realm.Reset(isolate, realm);
    global_resolver.Reset(isolate, resolver);

    PerIsolateData::Get(isolate)->DeleteDynamicImportData(import_data);

    Context::Scope context_scope(realm);
    std::string specifier = ToSTLString(isolate, v8_specifier);

    ModuleType module_type =
        ModuleEmbedderData::ModuleTypeFromImportSpecifierAndAttributes(
            specifier, import_attributes, false);

    if (module_type == ModuleType::kInvalid) {
      ThrowError(isolate, "Invalid module type was asserted");
      RejectPromiseIfExecutionIsNotTerminating(isolate, realm, resolver,
                                               try_catch);
      return;
    }

    i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
        GetModuleDataFromContext(realm);

    std::string source_url = referrer->IsNull()
                                 ? module_data->origin
                                 : ToSTLString(isolate, referrer.As<String>());
    std::string dir_name =
        DirName(NormalizeModuleSpecifier(source_url, GetWorkingDirectory()));
    std::string absolute_path = NormalizeModuleSpecifier(specifier, dir_name);

    switch (phase) {
      case ModuleImportPhase::kSource: {
        Local<Object> module_source;
        auto module_it = module_data->module_source_map.find(
            std::make_pair(absolute_path, module_type));
        if (module_it != module_data->module_source_map.end()) {
          module_source = module_it->second.Get(isolate);
        } else if (!FetchModuleSource(Local<Module>(), realm, absolute_path,
                                      module_type)
                        .ToLocal(&module_source)) {
          break;
        }
        Local<Promise::Resolver> module_resolver =
            Promise::Resolver::New(realm).ToLocalChecked();
        module_resolver->Resolve(realm, module_source).ToChecked();

        global_namespace_or_source.Reset(isolate, module_source);
        global_result_promise.Reset(isolate, module_resolver->GetPromise());
        break;
      }
      case v8::ModuleImportPhase::kDefer:
      case v8::ModuleImportPhase::kEvaluation: {
        Local<Module> root_module;
        auto module_it = module_data->module_map.find(
            std::make_pair(absolute_path, module_type));
        if (module_it != module_data->module_map.end()) {
          root_module = module_it->second.Get(isolate);
        } else if (!FetchModuleTree(Local<Module>(), realm, absolute_path,
                                    module_type)
                        .ToLocal(&root_module)) {
          break;
        }
        if (root_module
                ->InstantiateModule(realm, ResolveModuleCallback,
                                    ResolveModuleSourceCallback)
                .FromMaybe(false)) {
          if (phase == v8::ModuleImportPhase::kEvaluation) {
            MaybeLocal<Value> maybe_result = root_module->Evaluate(realm);
            if (maybe_result.IsEmpty()) break;
            global_result_promise.Reset(
                isolate, maybe_result.ToLocalChecked().As<Promise>());
            global_namespace_or_source.Reset(
                isolate, root_module->GetModuleNamespace(phase));
          } else {
            DCHECK_EQ(phase, ModuleImportPhase::kDefer);
            MaybeLocal<Value> maybe_result =
                root_module->EvaluateForImportDefer(realm);
            if (maybe_result.IsEmpty()) break;
            global_result_promise.Reset(
                isolate, maybe_result.ToLocalChecked().As<Promise>());
            global_namespace_or_source.Reset(
                isolate, root_module->GetModuleNamespace(phase));
          }
        }
        break;
      }
    }
  }

  if (global_result_promise.IsEmpty()) {
    HandleScope handle_scope(isolate);
    Local<Context> realm = global_realm.Get(isolate);
    Local<Promise::Resolver> resolver = global_resolver.Get(isolate);
    RejectPromiseIfExecutionIsNotTerminating(isolate, realm, resolver,
                                             try_catch);
    return;
  }

  {
    // This method is invoked from a microtask, where in general we may have
    // a non-trivial stack. Emptying the message queue below may trigger the
    // execution of a stackless GC. We need to override the embedder stack
    // state, to force scanning the stack, if this happens.
    i::Heap* heap = reinterpret_cast<i::Isolate*>(isolate)->heap();
    i::EmbedderStackStateScope scope(
        heap, i::EmbedderStackStateOrigin::kExplicitInvocation,
        StackState::kMayContainHeapPointers);
    EmptyMessageQueues(isolate);
  }

  // Setup callbacks, and then chain them to the result promise.
  HandleScope handle_scope(isolate);
  Local<Context> realm = global_realm.Get(isolate);
  Local<Promise::Resolver> resolver = global_resolver.Get(isolate);
  Local<Promise> result_promise = global_result_promise.Get(isolate);
  Local<Value> namespace_or_source = global_namespace_or_source.Get(isolate);

  Context::Scope context_scope(realm);

  // Chaining the promise generally does not throw, but execution may be
  // terminating (e.g. when within a worker being terminated). Check the return
  // value to display a helpful message.
  if (ChainDynamicImportPromise(isolate, realm, resolver, result_promise,
                                namespace_or_source)
          .IsNothing()) {
    RejectPromiseIfExecutionIsNotTerminating(isolate, realm, resolver,
                                             try_catch);
  }
}

void Shell::ProduceModuleCodeCacheAfterExecute(Isolate* isolate) {
  if (options.code_cache_options !=
          ShellOptions::CodeCacheOptions::kProduceCacheAfterExecute ||
      isolate->IsExecutionTerminating()) {
    return;
  }
  PerIsolateData* data = PerIsolateData::Get(isolate);
  Local<Context> realm =
      data->realms_[data->realm_current_].context.Get(isolate);
  Context::Scope context_scope(realm);
  i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
      GetModuleDataFromContext(realm);
  for (const auto& [source_str, mod] :
       module_data->modules_pending_code_cache) {
    Local<Module> m = mod.Get(isolate);
    ScriptCompiler::CachedData* cached_data =
        ScriptCompiler::CreateCodeCache(m->GetUnboundModuleScript());
    StoreInCodeCache(isolate, source_str.Get(isolate), cached_data,
                     ScriptType::kModule);
    delete cached_data;
  }
  module_data->modules_pending_code_cache.clear();
}

bool Shell::ExecuteModule(Isolate* isolate, const char* file_name) {
  HandleScope handle_scope(isolate);
  Global<Module> global_root_module;
  Global<Promise> global_result_promise;

  // Use a non-verbose TryCatch and report exceptions manually using
  // Shell::ReportException, because some errors (such as file errors) are
  // thrown without entering JS and thus do not trigger
  // isolate->ReportPendingMessages().
  TryCatch try_catch(isolate);

  {
    PerIsolateData* data = PerIsolateData::Get(isolate);
    Local<Context> realm =
        data->realms_[data->realm_current_].context.Get(isolate);
    Context::Scope context_scope(realm);

    std::string absolute_path =
        NormalizeModuleSpecifier(file_name, GetWorkingDirectory());

    i::CppGCManaged<ModuleEmbedderData>::Ptr module_data =
        GetModuleDataFromContext(realm);

    Local<Module> root_module;
    auto module_it = module_data->module_map.find(
        std::make_pair(absolute_path, ModuleType::kJavaScript));
    if (module_it != module_data->module_map.end()) {
      root_module = module_it->second.Get(isolate);
    } else if (!FetchModuleTree(Local<Module>(), realm, absolute_path,
                                ModuleType::kJavaScript)
                    .ToLocal(&root_module)) {
      CHECK(try_catch.HasCaught());
      ReportException(isolate, try_catch);
      return false;
    }
    global_root_module.Reset(isolate, root_module);

    module_data->origin = absolute_path;

    if (options.compile_only) return true;

    if (root_module
            ->InstantiateModule(realm, ResolveModuleCallback,
                                ResolveModuleSourceCallback)
            .FromMaybe(false)) {
      Local<Value> result;
      if (root_module->Evaluate(realm).ToLocal(&result)) {
        global_result_promise.Reset(isolate, result.As<Promise>());
      } else {
        CHECK(try_catch.HasTerminated());
        // Re-request terminate execution as it's been cleared, so
        // Shell::FinishExecuting doesn't waste time draining all enqueued tasks
        // and microtasks.
        isolate->TerminateExecution();
        return true;
      }
    }
  }

  if (!global_result_promise.IsEmpty()) {
    EmptyMessageQueues(isolate);
  } else {
    DCHECK(try_catch.HasCaught());
    ReportException(isolate, try_catch);
    return false;
  }

  // Loop until module execution finishes
  while (!try_catch.HasTerminated() &&
         (isolate->HasPendingBackgroundTasks() ||
          (i::ValueHelper::HandleAsValue(global_result_promise)->State() ==
               Promise::kPending &&
           reinterpret_cast<i::Isolate*>(isolate)
                   ->default_microtask_queue()
                   ->size() > 0))) {
    Shell::CompleteMessageLoop(isolate);
  }

  if (try_catch.HasTerminated()) {
    // Re-request terminate execution as it's been cleared, so
    // Shell::FinishExecuting doesn't waste time draining all enqueued tasks
    // and microtasks.
    isolate->TerminateExecution();
    return true;
  }

  {
    Local<Promise> result_promise = global_result_promise.Get(isolate);
    Local<Module> root_module = global_root_module.Get(isolate);

    if (result_promise->State() == Promise::kRejected) {
      // If the exception has been caught by the promise pipeline, we rethrow
      // here in order to ReportException.
      // TODO(cbruni): Clean this up after we create a new API for the case
      // where TLA is enabled.
      if (!try_catch.HasCaught()) {
        ThrowException(isolate, result_promise->Result());
      } else {
        DCHECK_EQ(try_catch.Exception(), result_promise->Result());
      }
      ReportException(isolate, try_catch);
      return false;
    }

    auto [stalled_modules, stalled_messages] =
        root_module->GetStalledTopLevelAwaitMessages(isolate);
    DCHECK_EQ(stalled_modules.size(), stalled_messages.size());
    if (stalled_messages.size() > 0) {
      Local<Message> message = stalled_messages[0];
      ReportException(isolate, message, v8::Exception::Error(message->Get()));
      return false;
    }
  }

  ProduceModuleCodeCacheAfterExecute(isolate);

  DCHECK(!try_catch.HasCaught());
  return true;
}

// Treat every line as a JSON value and parse it.
bool Shell::LoadJSON(Isolate* isolate, const char* file_name) {
  if (std::string_view(file_name).starts_with("data:")) {
    printf("d8: --json does not support data URLs\n");
    base::OS::ExitProcess(1);
  }

  HandleScope handle_scope(isolate);
  PerIsolateData* isolate_data = PerIsolateData::Get(isolate);
  Local<Context> realm =
      isolate_data->realms_[isolate_data->realm_current_].context.Get(isolate);
  Context::Scope context_scope(realm);
  TryCatch try_catch(isolate);

  std::string absolute_path = NormalizePath(file_name, GetWorkingDirectory());
  std::optional<base::UniqueArray<char>> data =
      ReadChars(absolute_path.c_str());
  if (!data) {
    printf("Error reading '%s'\n", file_name);
    base::OS::ExitProcess(1);
  }
  // TODO(C++23): Replace with std::ispanstream once Clang supports it.
  std::stringstream stream(std::string(data->data(), data->size()));
  std::string line;
  while (std::getline(stream, line, '\n')) {
    for (int r = 0; r < DeserializationRunCount(); ++r) {
      Local<String> source =
          String::NewFromUtf8(isolate, line.c_str()).ToLocalChecked();
      MaybeLocal<Value> maybe_value = JSON::Parse(realm, source);

      Local<Value> value;
      if (!maybe_value.ToLocal(&value)) {
        DCHECK(try_catch.HasCaught());
        ReportException(isolate, try_catch);
        return false;
      }
    }
  }
  return true;
}

PerIsolateData::PerIsolateData(Isolate* isolate) : isolate_(isolate) {
  isolate->SetData(0, this);
#ifdef V8_ENABLE_PROMISE_HOOKS
  if (i::v8_flags.expose_async_hooks) {
    async_hooks_wrapper_ = new AsyncHooks(isolate);
  }
#endif
  ignore_unhandled_promises_ = false;
}

PerIsolateData::~PerIsolateData() {
  isolate_->SetData(0, nullptr);  // Not really needed, just to be sure...
#ifdef V8_ENABLE_PROMISE_HOOKS
  if (i::v8_flags.expose_async_hooks) {
    delete async_hooks_wrapper_;  // This uses the isolate
  }
#endif
  for (DynamicImportData* data : import_data_) {
    delete data;
  }
}

void PerIsolateData::RemoveUnhandledPromise(Local<Promise> promise) {
  if (ignore_unhandled_promises_) return;
  // Remove handled promises from the list
  DCHECK_EQ(Isolate::GetCurrent(), isolate_);
  std::erase_if(unhandled_promises_, [&](const auto& entry) {
    return std::get<0>(entry).Get(isolate_) == promise;
  });
}

void PerIsolateData::AddUnhandledPromise(Local<Promise> promise,
                                         Local<Message> message,
                                         Local<Value> exception) {
  if (ignore_unhandled_promises_) return;
  DCHECK_EQ(Isolate::GetCurrent(), isolate_);
  unhandled_promises_.emplace_back(v8::Global<v8::Promise>(isolate_, promise),
                                   v8::Global<v8::Message>(isolate_, message),
                                   v8::Global<v8::Value>(isolate_, exception));
}

namespace {

// Returns true if a termination exception is currently pending OR if
// `isolate->TerminateExecution()` was re-requested on the stack guard before
// a TryCatch cleared the termination exception on exit (see ExecuteSource,
// ExecuteModule, and ProcessMessages).
bool IsExecutionTerminatingOrRequested(Isolate* isolate) {
  return isolate->IsExecutionTerminating() ||
         reinterpret_cast<i::Isolate*>(isolate)
             ->stack_guard()
             ->CheckTerminateExecution();
}

}  // namespace

int PerIsolateData::HandleUnhandledPromiseRejections() {
  // Avoid recursive calls to HandleUnhandledPromiseRejections.
  if (ignore_unhandled_promises_) return 0;
  if (IsExecutionTerminatingOrRequested(isolate_)) return 0;
  ignore_unhandled_promises_ = true;
  v8::HandleScope scope(isolate_);
  // Ignore promises that get added during error reporting.
  size_t i = 0;
  for (; i < unhandled_promises_.size(); i++) {
    const auto& tuple = unhandled_promises_[i];
    Local<v8::Message> message = std::get<1>(tuple).Get(isolate_);
    Local<v8::Value> value = std::get<2>(tuple).Get(isolate_);
    Shell::ReportException(isolate_, message, value);
  }
  unhandled_promises_.clear();
  ignore_unhandled_promises_ = false;
  return static_cast<int>(i);
}

void PerIsolateData::AddDynamicImportData(DynamicImportData* data) {
  SBXCHECK_EQ(import_data_.end(), import_data_.find(data));
  import_data_.insert(data);
}
void PerIsolateData::DeleteDynamicImportData(DynamicImportData* data) {
  SBXCHECK_NE(import_data_.end(), import_data_.find(data));
  import_data_.erase(data);
  delete data;
}
DynamicImportData* PerIsolateData::LookupImportData(void* data) {
  auto* result = static_cast<DynamicImportData*>(data);
  SBXCHECK_NE(import_data_.end(), import_data_.find(result));
  return result;
}

Local<FunctionTemplate> PerIsolateData::GetTestApiObjectCtor() const {
  return test_api_object_ctor_.Get(isolate_);
}

void PerIsolateData::SetTestApiObjectCtor(Local<FunctionTemplate> ctor) {
  test_api_object_ctor_.Reset(isolate_, ctor);
}

Local<FunctionTemplate> PerIsolateData::GetDomNodeCtor() const {
  return dom_node_ctor_.Get(isolate_);
}

void PerIsolateData::SetDomNodeCtor(Local<FunctionTemplate> ctor) {
  dom_node_ctor_.Reset(isolate_, ctor);
}

bool PerIsolateData::HasRunningSubscribedWorkers() {
  // Only consider subscribed workers, so that code that spawns a worker and
  // never subscribes to message events will quit.
  return !worker_message_callbacks_.empty();
}

void PerIsolateData::RegisterWorker(std::shared_ptr<Worker> worker) {
  registered_workers_.insert(std::move(worker));
}

void PerIsolateData::SubscribeWorkerOnMessage(
    const std::shared_ptr<Worker>& worker, Local<Context> context,
    Local<Function> callback) {
  if (!registered_workers_.contains(worker)) {
    // The worker has already terminated, so it won't be posting any more
    // messages. Don't try to subscribe to its events.
    fprintf(
        stderr,
        "Trying to subscribe to message events from a terminated worker -- "
        "consider registering the event handler before the event loop runs.\n");
    return;
  }
  worker_message_callbacks_.emplace(
      worker, std::make_pair(Global<Context>(isolate_, context),
                             Global<Function>(isolate_, callback)));
}

std::pair<Local<Context>, Local<Function>> PerIsolateData::GetWorkerOnMessage(
    const std::shared_ptr<Worker>& worker) const {
  auto it = worker_message_callbacks_.find(worker);
  if (it == worker_message_callbacks_.end()) {
    return {};
  }
  return {it->second.first.Get(isolate_), it->second.second.Get(isolate_)};
}

void PerIsolateData::UnregisterWorker(const std::shared_ptr<Worker>& worker) {
  registered_workers_.erase(worker);
  worker_message_callbacks_.erase(worker);
}

PerIsolateData::RealmScope::RealmScope(Isolate* isolate,
                                       const Global<Context>& context)
    : data_(PerIsolateData::Get(isolate)) {
  // Verify that we start with a clean microtask queue.
  CHECK_EQ(0, reinterpret_cast<i::Isolate*>(isolate)
                  ->default_microtask_queue()
                  ->size());
  data_->realm_current_ = 0;
  data_->realm_switch_ = 0;
  data_->realms_.clear();
  data_->realms_.emplace_back(data_->isolate_, context);
}

PerIsolateData::RealmScope::~RealmScope() {
  // Discard all pending microtasks to prevent them from leaking outside this
  // realm scope.
  reinterpret_cast<i::Isolate*>(data_->isolate_)
      ->default_microtask_queue()
      ->ClearMicrotasks();
  // Drop realms and the shared value to avoid keeping them alive.
  data_->realms_.clear();
  data_->realm_shared_.Reset();
}

PerIsolateData::ExplicitRealmScope::ExplicitRealmScope(PerIsolateData* data,
                                                       int index)
    : data_(data), index_(index) {
  realm_ = Local<Context>::New(data->isolate_, data->realms_[index_].context);
  realm_->Enter();
  previous_index_ = data->realm_current_;
  data->realm_stack_.push_back(previous_index_);
  data->realm_current_ = data->realm_switch_ = index_;
}

PerIsolateData::ExplicitRealmScope::~ExplicitRealmScope() {
  DCHECK_EQ(data_->realm_stack_.back(), previous_index_);
  data_->realm_stack_.pop_back();
  realm_->Exit();
  data_->realm_current_ = data_->realm_switch_ = previous_index_;
}

Local<Context> PerIsolateData::ExplicitRealmScope::context() const {
  return realm_;
}

int PerIsolateData::RealmFind(Local<Context> context) {
  for (size_t i = 0; i < realms_.size(); ++i) {
    if (realms_[i].context == context) return static_cast<int>(i);
  }
  return -1;
}

int PerIsolateData::RealmIndexOrThrow(
    const v8::FunctionCallbackInfo<v8::Value>& info, int arg_offset) {
  Isolate* isolate = info.GetIsolate();
  if (info.Length() < arg_offset || !info[arg_offset]->IsNumber()) {
    ThrowError(isolate, "Invalid argument");
    return -1;
  }
  int index =
      info[arg_offset]->Int32Value(isolate->GetCurrentContext()).FromMaybe(-1);
  if (index < 0 || static_cast<size_t>(index) >= realms_.size() ||
      realms_[index].context.IsEmpty()) {
    ThrowError(isolate, "Invalid realm index");
    return -1;
  }
  return index;
}

// GetTimestamp() returns a time stamp as double, measured in milliseconds.
// When v8_flags.correctness_fuzzer_suppressions is enabled it returns 0.
// When v8_flags.predictable mode is enabled it returns result of
// v8::Platform::MonotonicallyIncreasingTime().
double Shell::GetTimestamp() {
  if (i::v8_flags.correctness_fuzzer_suppressions) {
    return 0;
  } else if (i::v8_flags.predictable) {
    return g_platform->MonotonicallyIncreasingTime();
  } else {
    base::TimeDelta delta = base::TimeTicks::Now() - kInitialTicks;
    return delta.InMillisecondsF();
  }
}
uint64_t Shell::GetTracingTimestampFromPerformanceTimestamp(
    double performance_timestamp) {
  // Don't use this in --predictable mode, predictable timestamps don't
  // work well with tracing.
  DCHECK(!i::v8_flags.predictable);
  base::TimeDelta delta =
      base::TimeDelta::FromMillisecondsD(performance_timestamp);
  // See TracingController::CurrentTimestampMicroseconds().
  int64_t internal_value = (delta + kInitialTicks).ToInternalValue();
  DCHECK_GE(internal_value, 0);
  return internal_value;
}

#ifdef V8_OS_LINUX
bool SendPerfControlCommand(const char* command) {
  if (Shell::options.perf_ctl_fd != -1 && Shell::options.perf_ack_fd != -1) {
    size_t command_len = strlen(command);
    ssize_t ret = write(Shell::options.perf_ctl_fd, command, command_len);
    if (ret == -1) {
      fprintf(stderr, "perf_ctl write error: %s\n", strerror(errno));
      return false;
    }
    if (ret != static_cast<ssize_t>(command_len)) {
      fprintf(stderr, "perf_ctl write failed to write all bytes\n");
      return false;
    }

    char ack[6] = {0};
    ret = read(Shell::options.perf_ack_fd, ack, 5);
    ack[5] = '\0';
    if (ret == -1) {
      fprintf(stderr, "perf_ack read error: %s\n", strerror(errno));
      return false;
    }
    if (ret != 5) {
      fprintf(stderr, "perf_ack read failed to read all bytes\n");
      return false;
    }
    if (strcmp(ack, "ack\n") != 0) {
      fprintf(stderr, "perf_ack received invalid ack: %s\n", ack);
      return false;
    }
  }
  return true;
}
#endif

// performance.now() returns GetTimestamp().
void Shell::PerformanceNow(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  info.GetReturnValue().Set(GetTimestamp());
}

// performance.mark() records and returns a PerformanceEntry with the current
// timestamp.
void Shell::PerformanceMark(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  Local<Context> context = isolate->GetCurrentContext();

  if (info.Length() < 1 || !info[0]->IsString()) {
    ThrowError(isolate, "Invalid 'name' argument");
    return;
  }
  Local<String> name = info[0].As<String>();
  double timestamp = GetTimestamp();

  {
    String::Utf8Value utf8_name(isolate, name);
    data->performance_mark_map_[*utf8_name] = timestamp;
  }

  Local<Object> performance_entry = Object::New(isolate);
  performance_entry
      ->DefineOwnProperty(context,
                          String::NewFromUtf8Literal(isolate, "entryType"),
                          String::NewFromUtf8Literal(isolate, "mark"), ReadOnly)
      .Check();
  performance_entry
      ->DefineOwnProperty(context, String::NewFromUtf8Literal(isolate, "name"),
                          name, ReadOnly)
      .Check();
  performance_entry
      ->DefineOwnProperty(context,
                          String::NewFromUtf8Literal(isolate, "startTime"),
                          Number::New(isolate, timestamp), ReadOnly)
      .Check();
  performance_entry
      ->DefineOwnProperty(context,
                          String::NewFromUtf8Literal(isolate, "duration"),
                          Integer::New(isolate, 0), ReadOnly)
      .Check();

  info.GetReturnValue().Set(performance_entry);

#ifdef V8_OS_LINUX
  if (options.scope_linux_perf_to_mark_measure) {
    if (!SendPerfControlCommand("enable")) {
      options.perf_ctl_fd.Overwrite(-1);
      options.perf_ack_fd.Overwrite(-1);
    }
  }
#endif
}

bool Shell::LookupPerformanceMark(Isolate* isolate, v8::Local<String> name,
                                  double* result) {
  String::Utf8Value utf8_name(isolate, name);
  PerIsolateData* data = PerIsolateData::Get(isolate);
  if ((data->performance_mark_map_).find(*utf8_name) !=
      (data->performance_mark_map_).end()) {
    *result = (data->performance_mark_map_)[*utf8_name];
    return true;
  }
  std::ostringstream msg;
  msg << "Invalid performance.mark \"";
  msg << TruncateForError(*utf8_name) << "\" does not exist";
  ThrowError(isolate, msg.str());
  return false;
}

// performance.measure() records and returns a PerformanceEntry with a duration
// since a given mark, or since zero.
void Shell::PerformanceMeasure(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();

  if (info.Length() < 1 || !info[0]->IsString()) {
    ThrowError(isolate, "Invalid 'name' argument");
    return;
  }

  v8::Local<String> name = info[0].As<String>();
  double start_timestamp = 0;
  double end_timestamp = GetTimestamp();

#ifdef V8_OS_LINUX
  if (options.scope_linux_perf_to_mark_measure) {
    if (!SendPerfControlCommand("disable")) {
      options.perf_ctl_fd.Overwrite(-1);
      options.perf_ack_fd.Overwrite(-1);
    }
  }
#endif

  Local<Value> start_mark = info[1].As<Value>();
  if (start_mark->IsString()) {
    if (!LookupPerformanceMark(isolate, start_mark.As<String>(),
                               &start_timestamp)) {
      return;
    }
    if (info.Length() == 3) {
      Local<Value> end_mark = info[2].As<Value>();
      if (!end_mark->IsString()) {
        ThrowError(isolate, "Expect string as end mark.");
        return;
      } else if (!LookupPerformanceMark(isolate, end_mark.As<String>(),
                                        &end_timestamp)) {
        return;
      }
    }
  } else if (start_mark->IsUndefined()) {
    // Just use the default start_timestamp = 0;
  } else if (!start_mark->IsObject()) {
    ThrowError(isolate, "Invalid 'startMark' argument: Not an Object");
    return;
  } else if (info.Length() > 2) {
    ThrowError(isolate, "Too many arguments");
    return;
  } else {
    // Legacy d8 behavior, not spec-compliant, because we expect a
    // PerformanceMark-like object here, not the measureOptions argument
    // as per the spec.
    Local<Value> start_time_field;
    if (!start_mark.As<Object>()
             ->Get(context, String::NewFromUtf8Literal(isolate, "startTime"))
             .ToLocal(&start_time_field)) {
      return;
    }
    if (!start_time_field->IsNumber()) {
      ThrowError(isolate,
                 "Invalid 'startMark' argument: No numeric 'startTime' field");
      return;
    }
    start_timestamp = start_time_field.As<Number>()->Value();
  }

  if (options.trace_enabled) {
    size_t hash = base::hash_combine(name->GetIdentityHash(), start_timestamp,
                                     end_timestamp);

    String::Utf8Value utf8(isolate, name);
    TRACE_EVENT_COPY_NESTABLE_ASYNC_BEGIN_WITH_TIMESTAMP1(
        "v8", *utf8, static_cast<uint64_t>(hash),
        GetTracingTimestampFromPerformanceTimestamp(start_timestamp),
        "startTime", start_timestamp);
    TRACE_EVENT_COPY_NESTABLE_ASYNC_END_WITH_TIMESTAMP0(
        "v8", *utf8, static_cast<uint64_t>(hash),
        GetTracingTimestampFromPerformanceTimestamp(end_timestamp));
  }

  Local<Object> performance_entry = Object::New(isolate);
  performance_entry
      ->DefineOwnProperty(
          context, String::NewFromUtf8Literal(isolate, "entryType"),
          String::NewFromUtf8Literal(isolate, "measure"), ReadOnly)
      .Check();
  performance_entry
      ->DefineOwnProperty(context, String::NewFromUtf8Literal(isolate, "name"),
                          name, ReadOnly)
      .Check();
  performance_entry
      ->DefineOwnProperty(context,
                          String::NewFromUtf8Literal(isolate, "startTime"),
                          Number::New(isolate, start_timestamp), ReadOnly)
      .Check();
  performance_entry
      ->DefineOwnProperty(
          context, String::NewFromUtf8Literal(isolate, "duration"),
          Number::New(isolate, end_timestamp - start_timestamp), ReadOnly)
      .Check();

  info.GetReturnValue().Set(performance_entry);
}

// performance.measureMemory() implements JavaScript Memory API proposal.
// See https://github.com/ulan/javascript-agent-memory/blob/master/explainer.md.
void Shell::PerformanceMeasureMemory(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  v8::MeasureMemoryMode mode = v8::MeasureMemoryMode::kSummary;
  v8::Isolate* isolate = info.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();
  if (info.Length() >= 1 && info[0]->IsObject()) {
    Local<Object> object = info[0].As<Object>();
    Local<Value> value = TryGetValue(isolate, context, object, "detailed")
                             .FromMaybe(Local<Value>());
    if (value.IsEmpty()) {
      // Exception was thrown and scheduled, so return from the callback.
      return;
    }
    if (value->IsBoolean() && value->BooleanValue(isolate)) {
      mode = v8::MeasureMemoryMode::kDetailed;
    }
  }
  Local<v8::Promise::Resolver> promise_resolver =
      v8::Promise::Resolver::New(context).ToLocalChecked();
  isolate->MeasureMemory(v8::MeasureMemoryDelegate::Default(
                             isolate, context, promise_resolver, mode),
                         v8::MeasureMemoryExecution::kEager);
  info.GetReturnValue().Set(promise_resolver->GetPromise());
}

// Stub for differential fuzzing.
void Shell::PerformanceStub(const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(v8::Undefined(info.GetIsolate()));
}

// Realm.current() returns the index of the currently active realm.
void Shell::RealmCurrent(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmFind(isolate->GetEnteredOrMicrotaskContext());
  if (index == -1) return;
  info.GetReturnValue().Set(index);
}

// Realm.owner(o) returns the index of the realm that created o.
void Shell::RealmOwner(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  if (info.Length() < 1 || !info[0]->IsObject()) {
    ThrowError(isolate, "Invalid argument");
    return;
  }
  Local<Object> object =
      info[0]->ToObject(isolate->GetCurrentContext()).ToLocalChecked();
  i::DirectHandle<i::JSReceiver> i_object = Utils::OpenDirectHandle(*object);
  if (IsJSGlobalProxy(*i_object) &&
      i::Cast<i::JSGlobalProxy>(i_object)->IsDetached()) {
    return;
  }
  Local<Context> creation_context;
  if (!object->GetCreationContext(isolate).ToLocal(&creation_context)) {
    ThrowError(isolate, "object doesn't have creation context");
    return;
  }
  int index = data->RealmFind(creation_context);
  if (index == -1) return;
  info.GetReturnValue().Set(index);
}

bool Shell::ValidateRealmIndex(Isolate* isolate, PerIsolateData* data,
                               int index) {
  if (index >= 0 && static_cast<size_t>(index) < data->realms_.size() &&
      !data->realms_[index].context.IsEmpty()) {
    return true;
  }
  ThrowError(isolate, "Invalid realm index");
  return false;
}

bool Shell::ValidateRestrictedRealmIndex(Isolate* isolate, PerIsolateData* data,
                                         int index) {
  if (index == PerIsolateData::kMainRealmIndex ||
      index == data->realm_current_ || index == data->realm_switch_ ||
      std::find(data->realm_stack_.begin(), data->realm_stack_.end(), index) !=
          data->realm_stack_.end()) {
    // We cannot dispose or navigate away from the main realm, the current
    // realm, the realm we are currently switching to, or any realm on the
    // stack.
    ThrowError(isolate, "Invalid realm index");
    return false;
  }
  return ValidateRealmIndex(isolate, data, index);
}

// Realm.global(i) returns the global object of realm i.
// (Note that properties of global objects cannot be read/written cross-realm.)
void Shell::RealmGlobal(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  Local<Object> global =
      Local<Context>::New(isolate, data->realms_[index].context)->Global();
  // Sanity check that v8::Context::Global() returned global proxy.
  CHECK(IsJSGlobalProxy(*Utils::OpenDirectHandle(*global)));
  info.GetReturnValue().Set(global);
}

MaybeLocal<Context> Shell::CreateRealm(
    const v8::FunctionCallbackInfo<v8::Value>& info, int index,
    v8::MaybeLocal<Value> global_object, bool create_own_microtask_queue) {
  DCHECK(i::ValidateCallbackInfo(info));
  const char* kGlobalHandleLabel = "d8::realm";
  Isolate* isolate = info.GetIsolate();
  if (isolate->IsExecutionTerminating()) return MaybeLocal<Context>();

  TryCatch try_catch(isolate);
  PerIsolateData* data = PerIsolateData::Get(isolate);

  Local<ObjectTemplate> global_template = GetOrCreateGlobalTemplate(isolate);

  v8::MicrotaskQueue* microtask_queue = nullptr;
  if (create_own_microtask_queue) {
    microtask_queue = v8::MicrotaskQueue::New(isolate);
  }

  Local<Context> context =
      Context::New(isolate, nullptr, global_template, global_object,
                   DeserializeInternalFieldsCallback(), microtask_queue);
  if (context.IsEmpty()) return MaybeLocal<Context>();
  DCHECK(!try_catch.HasCaught());
  InitializeModuleEmbedderData(context);
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (UseMockDOM()) mock_dom::InitializeContext(isolate, context);
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM

  if (index < 0) {
    index = static_cast<int>(data->realms_.size());
    data->realms_.emplace_back(isolate, context);
  } else {
    data->realms_[index].context.Reset(isolate, context);
  }

  data->realms_[index].context.AnnotateStrongRetainer(kGlobalHandleLabel);

  info.GetReturnValue().Set(index);
  return context;
}

void Shell::DisposeRealm(const v8::FunctionCallbackInfo<v8::Value>& info,
                         int index) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  Local<Context> context = data->realms_[index].context.Get(isolate);
  data->realms_[index].context.Reset();
  context->DetachGlobal();
  // ContextDisposedNotification expects the disposed context to be entered.
  v8::Context::Scope scope(context);
  isolate->ContextDisposedNotification(v8::ContextDependants::kSomeDependants);
}

// Realm.create() creates a new realm with a distinct security token
// and returns its index.
void Shell::RealmCreate(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));

  // Explicitly check for stack overflows. This method can call into JS
  // code via extensions, and will consume significant stack space before that,
  // so that stack check might come too late.
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(info.GetIsolate());
  if (i::StackLimitCheck{i_isolate}.HasOverflowed()) {
    i_isolate->StackOverflow();
    return;
  }

  bool create_own_microtask_queue = false;
  if (info.Length() > 0 && info[0]->IsObject()) {
    Local<Object> realm_options = info[0].As<Object>();
    Local<Context> context = info.GetIsolate()->GetCurrentContext();
    Local<Value> value;
    v8::TryCatch try_catch(info.GetIsolate());
    try_catch.SetVerbose(true);
    if (realm_options
            ->Get(context, String::NewFromUtf8Literal(
                               info.GetIsolate(), "create_own_microtask_queue"))
            .ToLocal(&value)) {
      create_own_microtask_queue = value->BooleanValue(info.GetIsolate());
    }
  }

  CreateRealm(info, -1, v8::MaybeLocal<Value>(), create_own_microtask_queue);
}

// Realm.createAllowCrossRealmAccess() creates a new realm with the same
// security token as the current realm.
void Shell::RealmCreateAllowCrossRealmAccess(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));

  // Explicitly check for stack overflows. This method can call into JS
  // code via extensions, and will consume significant stack space before that,
  // so that stack check might come too late.
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(info.GetIsolate());
  if (i::StackLimitCheck{i_isolate}.HasOverflowed()) {
    i_isolate->StackOverflow();
    return;
  }

  Local<Context> context;
  if (CreateRealm(info, -1, v8::MaybeLocal<Value>()).ToLocal(&context)) {
    context->SetSecurityToken(
        info.GetIsolate()->GetEnteredOrMicrotaskContext()->GetSecurityToken());
  }
}

// Realm.navigate(i) creates a new realm with a distinct security token
// in place of realm i. The old context is disposed.
void Shell::RealmNavigate(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  // We cannot navigate away from the main realm, the current realm, or the
  // realm we are currently switching to.
  if (!ValidateRestrictedRealmIndex(isolate, data, index)) return;

  Local<Context> context =
      Local<Context>::New(isolate, data->realms_[index].context);
  v8::Local<Value> global = context->Global();
  CHECK(!global.IsEmpty());

  DisposeRealm(info, index);
  CreateRealm(info, index, global);
}

// Realm.navigateSameOrigin(i) creates a new realm with the same security token
// in place of realm i. The old realm's context is left around in detached
// state.
void Shell::RealmNavigateSameOrigin(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  // We cannot navigate away from the main realm, the current realm, or the
  // realm we are currently switching to.
  if (!ValidateRestrictedRealmIndex(isolate, data, index)) return;

  Local<Context> context =
      Local<Context>::New(isolate, data->realms_[index].context);
  v8::Local<Value> global = context->Global();
  context->DetachGlobal();
  CHECK(!global.IsEmpty());

  Local<Value> old_security_token = context->GetSecurityToken();
  Local<Context> new_context;
  if (CreateRealm(info, index, global).ToLocal(&new_context)) {
    new_context->SetSecurityToken(old_security_token);
  }
}

// Realm.detachGlobal(i) detaches the global objects of realm i from realm i.
void Shell::RealmDetachGlobal(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  // We cannot detach the global object of the main realm, the current realm, or
  // the realm we are currently switching to.
  if (!ValidateRestrictedRealmIndex(isolate, data, index)) return;

  HandleScope scope(isolate);
  Local<Context> realm =
      Local<Context>::New(isolate, data->realms_[index].context);
  realm->DetachGlobal();
}

// Realm.dispose(i) disposes the reference to the realm i.
void Shell::RealmDispose(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  // We cannot dispose the main realm, the current realm, or the realm we are
  // currently switching to.
  if (!ValidateRestrictedRealmIndex(isolate, data, index)) return;
  DisposeRealm(info, index);
}

// Realm.switch(i) switches to the realm i for consecutive interactive inputs.
void Shell::RealmSwitch(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  data->realm_switch_ = index;
}

// Realm.eval(i, s) evaluates s in realm i and returns the result.
void Shell::RealmEval(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int index = data->RealmIndexOrThrow(info, 0);
  if (index == -1) return;
  if (info.Length() < 2) {
    ThrowError(isolate, "Invalid argument");
    return;
  }

  Local<String> source;
  if (!ReadSource(info, 1, CodeType::kString).ToLocal(&source)) {
    if (reinterpret_cast<i::Isolate*>(isolate)->has_exception()) return;
    if (!ValidateRealmIndex(isolate, data, index)) return;
    ThrowError(isolate, "Invalid argument");
    return;
  }
  ScriptOrigin origin =
      CreateScriptOrigin(isolate, String::NewFromUtf8Literal(isolate, "(d8)"),
                         ScriptType::kClassic);

  if (isolate->IsExecutionTerminating()) return;
  if (!ValidateRealmIndex(isolate, data, index)) return;

  ScriptCompiler::Source script_source(source, origin);
  Local<UnboundScript> script;
  if (!ScriptCompiler::CompileUnboundScript(isolate, &script_source)
           .ToLocal(&script)) {
    return;
  }
  Local<Value> result;
  {
    PerIsolateData::ExplicitRealmScope realm_scope(data, index);
    if (!script->BindToCurrentContext()
             ->Run(realm_scope.context())
             .ToLocal(&result)) {
      return;
    }
  }
  info.GetReturnValue().Set(result);
}

// Realm.shared is an accessor for a single shared value across realms.
void Shell::RealmSharedGet(Local<Name> property,
                           const PropertyCallbackInfo<Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  if (data->realm_shared_.IsEmpty()) return;
  info.GetReturnValue().Set(data->realm_shared_);
}

void Shell::RealmSharedSet(Local<Name> property, Local<Value> value,
                           const PropertyCallbackInfo<Boolean>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  PerIsolateData* data = PerIsolateData::Get(isolate);
  data->realm_shared_.Reset(isolate, value);
}

void Shell::LogGetAndStop(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  HandleScope handle_scope(isolate);

  std::string file_name = i_isolate->v8_file_logger()->file_name();
  if (!i::LogFile::IsLoggingToTemporaryFile(file_name)) {
    ThrowError(isolate, "Only capturing from temporary files is supported.");
    return;
  }
  if (!i_isolate->v8_file_logger()->is_logging()) {
    ThrowError(isolate, "Logging not enabled.");
    return;
  }

  std::string raw_log;
  FILE* log_file = i_isolate->v8_file_logger()->TearDownAndGetLogFile();
  if (!log_file) {
    ThrowError(isolate, "Log file does not exist.");
    return;
  }

  bool exists = false;
  raw_log = i::ReadFile(log_file, &exists, true);
  base::Fclose(log_file);

  if (!exists) {
    ThrowError(isolate, "Unable to read log file.");
    return;
  }
  Local<String> result =
      String::NewFromUtf8(isolate, raw_log.c_str(), NewStringType::kNormal,
                          static_cast<int>(raw_log.size()))
          .ToLocalChecked();

  info.GetReturnValue().Set(result);
}

void Shell::TestVerifySourcePositions(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  // Check if the argument is a valid function.
  if (info.Length() != 1) {
    ThrowError(isolate, "Expected function as single argument.");
    return;
  }
  auto arg_handle = Utils::OpenHandle(*info[0]);
  if (!IsHeapObject(*arg_handle) ||
      !IsJSFunctionOrBoundFunctionOrWrappedFunction(
          *i::Cast<i::HeapObject>(arg_handle))) {
    ThrowError(isolate, "Expected function as single argument.");
    return;
  }

  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  HandleScope handle_scope(isolate);

  auto callable =
      i::Cast<i::JSFunctionOrBoundFunctionOrWrappedFunction>(arg_handle);
  while (IsJSBoundFunction(*callable) || IsJSWrappedFunction(*callable)) {
    internal::DisallowGarbageCollection no_gc;
    auto target =
        IsJSBoundFunction(*callable)
            ? i::Cast<i::JSBoundFunction>(callable)->bound_target_function()
            : i::Cast<i::JSWrappedFunction>(callable)
                  ->wrapped_target_function();
    if (!IsJSFunctionOrBoundFunctionOrWrappedFunction(target)) {
      internal::AllowGarbageCollection allow_gc;
      ThrowError(isolate, "Expected function as target.");
      return;
    }
    callable =
        handle(i::Cast<i::JSFunctionOrBoundFunctionOrWrappedFunction>(target),
               i_isolate);
  }

  i::DirectHandle<i::JSFunction> function = i::Cast<i::JSFunction>(callable);
  if (!function->shared()->HasBytecodeArray()) {
    ThrowError(isolate, "Function has no BytecodeArray attached.");
    return;
  }
  i::Handle<i::BytecodeArray> bytecodes =
      handle(function->shared()->GetBytecodeArray(i_isolate), i_isolate);
  i::interpreter::BytecodeArrayIterator bytecode_iterator(bytecodes);
  bool has_baseline = function->shared()->HasBaselineCode();
  i::Handle<i::TrustedByteArray> bytecode_offsets;
  std::unique_ptr<i::baseline::BytecodeOffsetIterator> offset_iterator;
  if (has_baseline) {
    bytecode_offsets =
        handle(function->shared()->GetCode(i_isolate)->bytecode_offset_table(),
               i_isolate);
    offset_iterator = std::make_unique<i::baseline::BytecodeOffsetIterator>(
        bytecode_offsets, bytecodes);
    // A freshly initiated BytecodeOffsetIterator points to the prologue.
    DCHECK_EQ(offset_iterator->current_pc_start_offset(), 0);
    DCHECK_EQ(offset_iterator->current_bytecode_offset(),
              i::kFunctionEntryBytecodeOffset);
    offset_iterator->Advance();
  }
  while (!bytecode_iterator.done()) {
    if (has_baseline) {
      if (offset_iterator->current_bytecode_offset() !=
          bytecode_iterator.current_offset()) {
        ThrowError(isolate, "Baseline bytecode offset mismatch.");
        return;
      }
      // Check that we map every address to this bytecode correctly.
      // The start address is exclusive and the end address inclusive.
      for (i::Address pc = offset_iterator->current_pc_start_offset() + 1;
           pc <= offset_iterator->current_pc_end_offset(); ++pc) {
        i::baseline::BytecodeOffsetIterator pc_lookup(bytecode_offsets,
                                                      bytecodes);
        pc_lookup.AdvanceToPCOffset(pc);
        if (pc_lookup.current_bytecode_offset() !=
            bytecode_iterator.current_offset()) {
          ThrowError(isolate,
                     "Baseline bytecode offset mismatch for PC lookup.");
          return;
        }
      }
    }
    bytecode_iterator.Advance();
    if (has_baseline && !bytecode_iterator.done()) {
      if (offset_iterator->done()) {
        ThrowError(isolate, "Missing bytecode(s) in baseline offset mapping.");
        return;
      }
      offset_iterator->Advance();
    }
  }
  if (has_baseline && !offset_iterator->done()) {
    ThrowError(isolate, "Excess offsets in baseline offset mapping.");
    return;
  }
}

void Shell::InstallConditionalFeatures(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  isolate->InstallConditionalFeatures(isolate->GetCurrentContext());
}

// async_hooks.createHook() registers functions to be called for different
// lifetime events of each async operation.
void Shell::AsyncHooksCreateHook(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
#ifdef V8_ENABLE_PROMISE_HOOKS
  Local<Object> wrap =
      PerIsolateData::Get(info.GetIsolate())->GetAsyncHooks()->CreateHook(info);
  info.GetReturnValue().Set(wrap);
#else
  ThrowError(info.GetIsolate(), "async_hooks requires v8_enable_promise_hooks");
#endif
}

// async_hooks.executionAsyncId() returns the asyncId of the current execution
// context.
void Shell::AsyncHooksExecutionAsyncId(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
#ifdef V8_ENABLE_PROMISE_HOOKS
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  info.GetReturnValue().Set(v8::Number::New(
      isolate,
      PerIsolateData::Get(isolate)->GetAsyncHooks()->GetExecutionAsyncId()));
#else
  ThrowError(info.GetIsolate(), "async_hooks requires v8_enable_promise_hooks");
#endif
}

void Shell::AsyncHooksTriggerAsyncId(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
#ifdef V8_ENABLE_PROMISE_HOOKS
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  info.GetReturnValue().Set(v8::Number::New(
      isolate,
      PerIsolateData::Get(isolate)->GetAsyncHooks()->GetTriggerAsyncId()));
#else
  ThrowError(info.GetIsolate(), "async_hooks requires v8_enable_promise_hooks");
#endif
}

static v8::debug::DebugDelegate dummy_delegate;

void Shell::EnableDebugger(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::debug::SetDebugDelegate(info.GetIsolate(), &dummy_delegate);
}

void Shell::DisableDebugger(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::debug::SetDebugDelegate(info.GetIsolate(), nullptr);
}

void Shell::SetPromiseHooks(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  if (i::v8_flags.correctness_fuzzer_suppressions) {
    // Setting promise hooks dynamically has unexpected timing side-effects
    // with certain promise optimizations. We might not get all callbacks for
    // previously scheduled Promises or optimized code-paths that skip Promise
    // creation.
    ThrowError(isolate,
               "d8.promise.setHooks is disabled with "
               "--correctness-fuzzer-suppressions");
    return;
  }
#ifdef V8_ENABLE_JAVASCRIPT_PROMISE_HOOKS
  Local<Context> context = isolate->GetCurrentContext();
  HandleScope handle_scope(isolate);

  context->SetPromiseHooks(
      info[0]->IsFunction() ? info[0].As<Function>() : Local<Function>(),
      info[1]->IsFunction() ? info[1].As<Function>() : Local<Function>(),
      info[2]->IsFunction() ? info[2].As<Function>() : Local<Function>(),
      info[3]->IsFunction() ? info[3].As<Function>() : Local<Function>());

  info.GetReturnValue().Set(v8::Undefined(isolate));
#else   // V8_ENABLE_JAVASCRIPT_PROMISE_HOOKS
  ThrowError(isolate,
             "d8.promise.setHooks is disabled due to missing build flag "
             "v8_enabale_javascript_in_promise_hooks");
#endif  // V8_ENABLE_JAVASCRIPT_PROMISE_HOOKS
}

void Shell::SerializerSerialize(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  Local<Context> context = isolate->GetCurrentContext();

  ValueSerializer serializer(isolate);
  serializer.WriteHeader();
  for (int i = 0; i < info.Length(); i++) {
    bool ok;
    if (!serializer.WriteValue(context, info[i]).To(&ok)) return;
  }
  Local<v8::ArrayBuffer> buffer;
  {
    std::pair<uint8_t*, size_t> pair = serializer.Release();
    buffer = ArrayBuffer::New(isolate, pair.second);
    memcpy(buffer->GetBackingStore()->Data(), pair.first, pair.second);
    free(pair.first);
  }
  info.GetReturnValue().Set(buffer);
}

void Shell::SerializerDeserialize(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  Local<Context> context = isolate->GetCurrentContext();

  if (!info[0]->IsArrayBuffer()) {
    ThrowError(isolate, "Can only deserialize from an ArrayBuffer");
    return;
  }
  std::shared_ptr<BackingStore> backing_store =
      info[0].As<ArrayBuffer>()->GetBackingStore();
  const size_t byte_length = backing_store->ByteLength();
  const uint8_t* data = static_cast<const uint8_t*>(backing_store->Data());
  bool using_mock_allocator = i::v8_flags.mock_arraybuffer_allocator;
#ifdef V8_OS_LINUX
  using_mock_allocator |= i::v8_flags.multi_mapped_mock_allocator;
#endif
  std::unique_ptr<uint8_t, base::FreeDeleter> data_copy;
  if (byte_length > 0 && !using_mock_allocator) {
    // ValueDeserializer requires input buffers outside the sandbox so
    // concurrent in-sandbox writes cannot mutate wire bytes mid-decode.
    constexpr size_t kMaxDeserializeBytes = size_t{1} * i::GB;
    uint8_t* raw_copy = byte_length <= kMaxDeserializeBytes
                            ? static_cast<uint8_t*>(base::Malloc(byte_length))
                            : nullptr;
    if (raw_copy == nullptr) {
      ThrowError(isolate, "Buffer is too large to deserialize");
      return;
    }
    data_copy.reset(raw_copy);
    base::Relaxed_Memcpy(reinterpret_cast<base::Atomic8*>(raw_copy),
                         reinterpret_cast<const base::Atomic8*>(data),
                         byte_length);
    data = raw_copy;
  }
  ValueDeserializer deserializer(isolate, data, byte_length);
  bool ok;
  if (!deserializer.ReadHeader(context).To(&ok)) return;
  Local<Value> result;
  if (!deserializer.ReadValue(context).ToLocal(&result)) return;
  info.GetReturnValue().Set(result);
}

#if V8_ENABLE_WEBASSEMBLY

namespace {

using WasmSerializedBytesHash = std::array<uint8_t, kSizeOfSha256Digest>;

// The `d8.wasm.serializeModule` and `d8.wasm.deserializeModule` APIs are
// constrained to only allow deserializing bytes that were previously produced
// via serialization. This is how embedders will use the API as well, and
// deserialization cannot safely handle manipulated bytes.
// Use SHA-256 instead of a non-cryptographic hash so neither fuzzers nor
// automated tools can forge second preimages to feed manipulated bytes into
// deserialization.
base::LazyMutex wasm_serialized_bytes_mutex = LAZY_MUTEX_INITIALIZER;
std::set<WasmSerializedBytesHash> wasm_serialized_bytes_hashes;

WasmSerializedBytesHash ComputeWasmSerializedBytesHash(
    std::span<const uint8_t> wire_bytes,
    std::span<const uint8_t> serialized_bytes) {
  i::Sha256Stream sha256;
  uint64_t wire_bytes_size = wire_bytes.size();
  sha256.Update(&wire_bytes_size, sizeof(wire_bytes_size));
  sha256.Update(wire_bytes.data(), wire_bytes.size());
  sha256.Update(serialized_bytes.data(), serialized_bytes.size());
  WasmSerializedBytesHash digest;
  sha256.Final(digest.data());
  return digest;
}

}  // namespace

void Shell::WasmSerializeModule(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  if (!info[0]->IsWasmModuleObject()) {
    ThrowError(isolate, "First argument must be a WasmModuleObject");
    return;
  }

  i::DirectHandle<i::WasmModuleObject> module_obj =
      i::Cast<i::WasmModuleObject>(Utils::OpenHandle(*info[0]));

  i::CppGCManaged<i::wasm::NativeModule>::Ptr native_module =
      module_obj->native_module();
  DCHECK(!native_module->compilation_state()->failed());

  i::wasm::WasmSerializer wasm_serializer(native_module.raw());

  // The content of the serialized byte buffer is nondeterministic (depends
  // e.g. on timing, but also on the platform and on enabled features).
  // Thus, return an empty array for correctness fuzzing.
  size_t byte_length = i::v8_flags.correctness_fuzzer_suppressions
                           ? 0
                           : wasm_serializer.GetSerializedNativeModuleSize();

  // Serialize into an off-heap buffer outside the sandbox first so concurrent
  // in-sandbox writes cannot tamper with the serialized bytes before we hash
  // them.
  base::UniqueArray<uint8_t> byte_buffer =
      base::UniqueArray<uint8_t>::NewForOverwrite(byte_length);
  if (!i::v8_flags.correctness_fuzzer_suppressions &&
      !wasm_serializer.SerializeNativeModule(byte_buffer.as_span())) {
    CHECK(i::v8_flags.fuzzing);
    return;
  }

  // Remember a SHA-256 hash of the wire bytes and serialized bytes. This will
  // be used to check that only previously serialized bytes are accepted when
  // deserializing.
  {
    WasmSerializedBytesHash hash = ComputeWasmSerializedBytesHash(
        native_module->wire_bytes(), byte_buffer.as_span());
    base::MutexGuard mutex_guard(wasm_serialized_bytes_mutex.Pointer());
    wasm_serialized_bytes_hashes.insert(hash);
  }

  Local<ArrayBuffer> array_buffer = ArrayBuffer::New(isolate, byte_length);
  if (byte_length > 0) {
    base::MemCopy(array_buffer->GetBackingStore()->Data(), byte_buffer.data(),
                  byte_length);
  }

  info.GetReturnValue().Set(array_buffer);
}

void Shell::WasmDeserializeModule(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  static std::atomic<bool> print_warning{true};
  if (print_warning.exchange(false, std::memory_order_relaxed)) {
    i::PrintF(
        "NOTE: d8.wasm.deserializeModule() is not safe against manipulated "
        "input. It's not VRP eligible.\n");
  }
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  HandleScope handle_scope(isolate);
  if (!info[0]->IsArrayBuffer()) {
    ThrowError(isolate, "First argument must be an ArrayBuffer");
    return;
  }
  if (!info[1]->IsTypedArray()) {
    ThrowError(isolate, "Second argument must be a TypedArray");
    return;
  }

  i::wasm::WasmEnabledFeatures enabled_features =
      i::wasm::WasmEnabledFeatures::FromIsolate(i_isolate);
  i::wasm::CompileTimeImports compile_time_imports =
      i::WasmJs::CompileTimeImportsFromArgument(
          Utils::OpenDirectHandle(*info[2]), i_isolate, enabled_features);
  // Evaluating compile-time imports calls into JS and can throw.
  if (i_isolate->has_exception()) return;

  Local<ArrayBuffer> serialized_bytes_buffer = info[0].As<ArrayBuffer>();
  Local<ArrayBufferView> wire_bytes_view = info[1].As<ArrayBufferView>();

  // Note: These checks must be executed *after* evaluating compile time
  // imports, as that calls back into JS and can detach buffers.
  if (serialized_bytes_buffer->WasDetached()) {
    ThrowError(isolate, "First argument is detached");
    return;
  }
  if (wire_bytes_view->GetBuffer()->WasDetached()) {
    ThrowError(isolate, "Second argument's buffer is detached");
    return;
  }

  // Make copies of the provided buffers, to avoid manipulation during
  // deserialization.
  // For the wire bytes, we need a new copy anyway for storing in the new
  // NativeModule (if it does not come from the cache).
  base::UniqueArray<const uint8_t> wire_bytes_vec = ([&] {
    size_t length = wire_bytes_view->ByteLength();
    auto vec = base::UniqueArray<uint8_t>::NewForOverwrite(length);
    CHECK_EQ(length, wire_bytes_view->CopyContents(vec.data(), length));
    return vec;  // `UniqueArray<uint8_t>` to `UniqueArray<const uint8_t>`.
  })();
  base::UniqueArray<uint8_t> serialized_bytes_vec = base::UniqueCopyOf(
      reinterpret_cast<uint8_t*>(serialized_bytes_buffer->Data()),
      serialized_bytes_buffer->ByteLength());

  // Check that we only try to deserialize bytes that we previously produced via
  // serialization (matching the exact wire bytes).
  bool is_known_hash = false;
  {
    WasmSerializedBytesHash hash = ComputeWasmSerializedBytesHash(
        wire_bytes_vec.as_span(), serialized_bytes_vec.as_span());
    base::MutexGuard mutex_guard(wasm_serialized_bytes_mutex.Pointer());
    is_known_hash = wasm_serialized_bytes_hashes.contains(hash);
  }
  if (!is_known_hash) {
    ThrowError(isolate, "Trying to deserialize manipulated bytes");
    return;
  }

  i::DirectHandle<i::WasmModuleObject> module_object;

  // For correctness fuzzing, the `serializeModule` function always returns an
  // empty buffer. We thus have to accept this empty buffer again here, and
  // compile the wire bytes directly.
  if (i::v8_flags.correctness_fuzzer_suppressions) {
    CHECK(serialized_bytes_vec.empty());
    i::wasm::ErrorThrower thrower{i_isolate, "d8.wasm.deserializeModule"};
    if (!i::wasm::GetWasmEngine()
             ->SyncCompile(i_isolate, enabled_features,
                           std::move(compile_time_imports), &thrower,
                           std::move(wire_bytes_vec))
             .ToHandle(&module_object)) {
      // Compilation can still fail if compile-time imports do not match;
      // `thrower` schedules the exception on destruction.
      CHECK(thrower.error());
      return;
    }
    DCHECK(!thrower.error());
  } else {
    // Note that {wasm::DeserializeNativeModule} will allocate. We assume the
    // JSArrayBuffer backing store doesn't get relocated.
    if (!i::wasm::DeserializeNativeModule(
             i_isolate, enabled_features, serialized_bytes_vec.as_span(),
             wire_bytes_vec, compile_time_imports, {})
             .ToHandle(&module_object)) {
      // Deserialization failed, probably because of mismatched compile time
      // imports. Invalid wire bytes are unlikely because of the hash check
      // above.
      ThrowError(isolate,
                 "Deserialization failed, probably because of mismatched "
                 "compile time imports");
      return;
    }
  }

  info.GetReturnValue().Set(Utils::ToLocal(module_object));
}

#endif  // V8_ENABLE_WEBASSEMBLY

void Shell::ProfilerSetOnProfileEndListener(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  if (!info[0]->IsFunction()) {
    ThrowError(isolate, "The OnProfileEnd listener has to be a function");
    return;
  }
  base::MutexGuard lock_guard(&profiler_end_callback_lock_);
  profiler_end_callback_[isolate] =
      std::make_pair(Global<Function>(isolate, info[0].As<Function>()),
                     Global<Context>(isolate, isolate->GetCurrentContext()));
}

bool Shell::HasOnProfileEndListener(Isolate* isolate) {
  base::MutexGuard lock_guard(&profiler_end_callback_lock_);
  return profiler_end_callback_.find(isolate) != profiler_end_callback_.end();
}

void Shell::ResetOnProfileEndListener(Isolate* isolate) {
  {
    base::MutexGuard lock_guard(&profiler_end_callback_lock_);
    profiler_end_callback_.erase(isolate);
  }

  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  D8Console* console =
      reinterpret_cast<D8Console*>(i_isolate->console_delegate());
  if (console) {
    console->DisposeProfiler();
  }
}

void Shell::ResetIsolateStateForReprl(Isolate* isolate) {
  // A testcase can terminate itself, for example with %TerminateExecution().
  // Shell::ExecuteSource then keeps the termination requested, which would
  // stop the next testcase at once.
  isolate->CancelTerminateExecution();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  i_isolate->descriptor_lookup_cache()->Clear();
  i_isolate->compilation_cache()->Clear();
  i_isolate->set_force_slow_path(i::v8_flags.force_slow_path);

#ifdef V8_ENABLE_ALLOCATION_TIMEOUT
  i_isolate->heap()->ResetAllocationTimeouts();
#endif  // V8_ENABLE_ALLOCATION_TIMEOUT
#ifdef DEBUG
  if (i::v8_flags.inline_new) {
    i_isolate->heap()->EnableInlineAllocation();
  } else {
    i_isolate->heap()->DisableInlineAllocation();
  }
#endif  // DEBUG

  ResetOnProfileEndListener(isolate);
  v8::debug::SetDebugDelegate(isolate, nullptr);
#if V8_ENABLE_WEBASSEMBLY
  v8::debug::LeaveDebuggingForIsolate(isolate);
  i::wasm::GetWasmEngine()->ClearNativeModuleCacheForTesting();
#endif  // V8_ENABLE_WEBASSEMBLY
#ifdef V8_ENABLE_SPARKPLUG
  i_isolate->baseline_batch_compiler()->FlushForTesting();
#endif  // V8_ENABLE_SPARKPLUG

  // Discard leftover concurrent TurboFan/Maglev jobs (e.g. started while
  // reporting unhandled rejections, or left unfinalized).
  i_isolate->AbortConcurrentOptimization(i::BlockingBehavior::kBlock);
  // Re-enable optimization finalization in case a testcase called
  // %DisableOptimizationFinalization() without %FinalizeOptimization().
  if (i_isolate->concurrent_recompilation_enabled()) {
    i_isolate->optimizing_compile_dispatcher()->set_finalize(true);
  }
  // Clear code-install interrupts set by the discarded jobs.
  i_isolate->stack_guard()->ClearInstallCode();
  i_isolate->stack_guard()->ClearInstallMaglevCode();
  // Drain any remaining interrupts (e.g. %ScheduleGCInStackCheck()), looping
  // in case handling an interrupt requests another (e.g. WASM_CODE_GC).
  while (i_isolate->stack_guard()->HasPendingInterrupts()) {
    HandleScope handle_scope(isolate);
    i::Tagged<i::Object> result = i_isolate->stack_guard()->HandleInterrupts();
    DCHECK(!i::IsExceptionHole(result));
    DCHECK(!i_isolate->has_exception());
    USE(result);
  }
  // Reset after draining interrupts in case an interrupt triggered a GC.
  i_isolate->heap()->reset_stress_compaction_gc_count();

  i::Protectors::ResetForReprl(i_isolate);
}

void Shell::ProfilerTriggerSample(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  D8Console* console =
      reinterpret_cast<D8Console*>(i_isolate->console_delegate());
  if (console && console->profiler()) {
    v8::CpuProfiler::CollectSample(isolate);
  }
}

void Shell::TriggerOnProfileEndListener(Isolate* isolate, std::string profile) {
  CHECK(HasOnProfileEndListener(isolate));
  Local<Function> callback;
  Local<Context> context;
  Local<Value> argv[1] = {
      String::NewFromUtf8(isolate, profile.c_str()).ToLocalChecked()};
  {
    base::MutexGuard lock_guard(&profiler_end_callback_lock_);
    auto& callback_pair = profiler_end_callback_[isolate];
    callback = callback_pair.first.Get(isolate);
    context = callback_pair.second.Get(isolate);
  }
  TryCatch try_catch(isolate);
  try_catch.SetVerbose(true);
  USE(callback->Call(context, Undefined(isolate), 1, argv));
}

void WriteToFile(FILE* file, const v8::FunctionCallbackInfo<v8::Value>& info,
                 int first_arg_index = 0) {
  Isolate* isolate = info.GetIsolate();
  for (int i = first_arg_index; i < info.Length(); i++) {
    HandleScope handle_scope(isolate);
    if (i != first_arg_index) {
      fprintf(file, " ");
    }

    // Explicitly catch potential exceptions in toString().
    v8::TryCatch try_catch(isolate);
    Local<Value> arg = info[i];
    Local<String> str_obj;

    if (arg->IsSymbol()) {
      arg = arg.As<Symbol>()->Description(isolate);
    }
    if (!arg->ToString(isolate->GetCurrentContext()).ToLocal(&str_obj)) {
      try_catch.ReThrow();
      return;
    }

    v8::String::Utf8Value str(isolate, str_obj);
    size_t n = fwrite(*str, sizeof(**str), str.length(), file);
    if (n != str.length()) {
      printf("Error in fwrite\n");
      base::OS::ExitProcess(1);
    }
  }
}

void WriteAndFlush(FILE* file,
                   const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  WriteToFile(file, info);
  fprintf(file, "\n");
  fflush(file);
}

void Shell::Print(const v8::FunctionCallbackInfo<v8::Value>& info) {
  WriteAndFlush(stdout, info);
}

void Shell::PrintErr(const v8::FunctionCallbackInfo<v8::Value>& info) {
  WriteAndFlush(stderr, info);
}

void Shell::WriteStdout(const v8::FunctionCallbackInfo<v8::Value>& info) {
  WriteToFile(stdout, info);
}

// There are two overloads of writeFile().
//
// The first parameter is always the filename.
//
// If there are exactly 2 arguments, and the second argument is an ArrayBuffer
// or an ArrayBufferView, write the binary contents into the file.
//
// Otherwise, convert arguments to UTF-8 strings, and write them to the file,
// separated by space.
void Shell::WriteFile(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  SafeUtf8Value file_name(isolate, info[0]);
  if (!file_name) return;
  FILE* file;
  if (info.Length() == 2 &&
      (info[1]->IsArrayBuffer() || info[1]->IsArrayBufferView())) {
    file = base::Fopen(*file_name, "wb");
    if (file == nullptr) {
      ThrowError(isolate, "Error opening file");
      return;
    }

    void* data;
    size_t length;
    if (info[1]->IsArrayBuffer()) {
      Local<v8::ArrayBuffer> buffer = Local<v8::ArrayBuffer>::Cast(info[1]);
      length = buffer->ByteLength();
      data = buffer->Data();
    } else {
      Local<v8::ArrayBufferView> buffer_view =
          Local<v8::ArrayBufferView>::Cast(info[1]);
      length = buffer_view->ByteLength();
      data = static_cast<uint8_t*>(buffer_view->GetBuffer()->Data()) +
             buffer_view->ByteOffset();
    }
    fwrite(data, 1, length, file);
  } else {
    file = base::Fopen(*file_name, "w");
    if (file == nullptr) {
      ThrowError(isolate, "Error opening file");
      return;
    }
    WriteToFile(file, info, 1);
  }
  base::Fclose(file);
}

void Shell::ReadFile(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  SafeUtf8Value file_name(isolate, info[0]);
  if (!file_name) return;
  if (info.Length() == 2) {
    SafeUtf8Value format(isolate, info[1]);
    if (!format) return;
    if (std::strcmp(*format, "binary") == 0) {
      ReadBuffer(info);
      return;
    }
  }
  Local<String> source;
  if (!ReadFile(isolate, *file_name).ToLocal(&source)) return;
  info.GetReturnValue().Set(source);
}

#if V8_TARGET_OS_LINUX && V8_ENABLE_WEBASSEMBLY
void Shell::CreateWasmMemoryMapDescriptor(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  CHECK(i::v8_flags.wasm_memory_control);
  CHECK(!i::v8_flags.fuzzing);
  DCHECK(i::ValidateCallbackInfo(info));
  SafeUtf8Value file_name(isolate, info[0]);
  if (!file_name) return;

  int file_descriptor = open(*file_name, O_RDWR);

  WasmMemoryMapDescriptor::WasmFileDescriptor wasm_fd =
      static_cast<WasmMemoryMapDescriptor::WasmFileDescriptor>(file_descriptor);
  info.GetReturnValue().Set(v8::WasmMemoryMapDescriptor::New(isolate, wasm_fd));
}
#endif  // V8_TARGET_OS_LINUX

MaybeLocal<String> Shell::ReadFromStdin(Isolate* isolate) {
  static const int kBufferSize = 256;
  char buffer[kBufferSize];
  Local<String> accumulator = String::NewFromUtf8Literal(isolate, "");
  // Flush stdout before reading stdin, as stdout isn't guaranteed to be flushed
  // automatically.
  fflush(stdout);
  while (true) {
    // Continue reading if the line ends with an escape '\\' or the line has
    // not been fully read into the buffer yet (does not end with '\n').
    // If fgets gets an error, throw and give up.
    char* input = nullptr;
    input = fgets(buffer, kBufferSize, stdin);
    if (ferror(stdin)) {
      ThrowError(isolate, "Error while reading from stdin");
      return {};
    }
    if (input == nullptr) {
      if (accumulator->Length() == 0) return {};
      return accumulator;
    }
    int length = base::checked_cast<int>(strlen(buffer));
    if (length == 0) {
      return accumulator;
    } else if (buffer[length - 1] != '\n') {
      accumulator = String::Concat(
          isolate, accumulator,
          String::NewFromUtf8(isolate, buffer, NewStringType::kNormal, length)
              .ToLocalChecked());
    } else if (length > 1 && buffer[length - 2] == '\\') {
      buffer[length - 2] = '\n';
      accumulator =
          String::Concat(isolate, accumulator,
                         String::NewFromUtf8(isolate, buffer,
                                             NewStringType::kNormal, length - 1)
                             .ToLocalChecked());
    } else {
      return String::Concat(
          isolate, accumulator,
          String::NewFromUtf8(isolate, buffer, NewStringType::kNormal,
                              length - 1)
              .ToLocalChecked());
    }
    if (accumulator.IsEmpty()) {
      ThrowError(isolate, "String limit exceeded");
      return {};
    }
  }
}

void Shell::ExecuteFile(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  for (int i = 0; i < info.Length(); i++) {
    if (isolate->IsExecutionTerminating()) return;
    HandleScope handle_scope(isolate);
    SafeUtf8Value file_name(isolate, info[i]);
    if (!file_name) return;
    if (!ExecuteSource(isolate, Source::FromFile(*file_name),
                       file_name.string(), kNoReportExceptions)) {
      return;
    }
  }
}

namespace {

// The delay argument of setTimeout() and setInterval(), in seconds.
double TimerDelayInSeconds(const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (info.Length() < 2 || !info[1]->IsNumber()) return 0;
  double delay_ms = info[1].As<v8::Number>()->Value();
  return delay_ms > 0 ? delay_ms / 1000 : 0;
}

void PostTimerTask(Isolate* isolate, std::unique_ptr<v8::Task> task,
                   double delay_in_seconds) {
  std::shared_ptr<v8::TaskRunner> runner =
      g_platform->GetForegroundTaskRunner(isolate);
  if (Shell::options.mock_dom) {
    runner->PostDelayedTask(std::move(task), delay_in_seconds);
  } else {
    // Plain d8 ignores the delay.
    runner->PostTask(std::move(task));
  }
}

// False if |context| is a mock DOM page that has been navigated away from.
bool ShouldRunTimers(Local<Context> context) {
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (Shell::options.mock_dom) return mock_dom::ShouldRunTasks(context);
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  return true;
}

void CallTimerCallback(Isolate* isolate, Local<Context> context,
                       Local<Function> callback, int argc,
                       Local<Value> argv[]) {
  Context::Scope context_scope(context);
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (Shell::options.mock_dom) {
    // A page's callbacks are called on its window, and their exceptions go to
    // the page's error handling.
    TryCatch try_catch(isolate);
    if (!callback->Call(context, context->Global(), argc, argv).IsEmpty()) {
      return;
    }
    if (!try_catch.HasCaught() || try_catch.HasTerminated()) return;
    if (!mock_dom::ReportException(isolate, context, try_catch.Exception(),
                                   try_catch.Message())) {
      Shell::ReportException(isolate, try_catch);
    }
    return;
  }
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  // An exception is reported by d8's message listener.
  USE(callback->Call(context, Undefined(isolate), argc, argv));
}

class SetTimeoutTask : public v8::Task {
 public:
  SetTimeoutTask(v8::Isolate* isolate, int id, v8::Local<v8::Context> context,
                 v8::Local<v8::Function> callback)
      : isolate_(isolate),
        id_(id),
        context_(isolate, context),
        callback_(isolate, callback) {}

  void Run() override {
    // Not active anymore means it was cleared.
    if (!PerIsolateData::Get(isolate_)->RemoveTimer(id_)) return;
    HandleScope scope(isolate_);
    Local<Context> context = context_.Get(isolate_);
    if (!ShouldRunTimers(context)) return;
    CallTimerCallback(isolate_, context, callback_.Get(isolate_), 0, nullptr);
  }

 private:
  v8::Isolate* isolate_;
  int id_;
  v8::Global<v8::Context> context_;
  v8::Global<v8::Function> callback_;
};

class SetIntervalTask : public v8::Task {
 public:
  SetIntervalTask(v8::Isolate* isolate, int id, double delay_in_seconds,
                  v8::Local<v8::Context> context,
                  v8::Local<v8::Function> callback)
      : isolate_(isolate),
        id_(id),
        delay_in_seconds_(delay_in_seconds),
        context_(isolate, context),
        callback_(isolate, callback) {}

  void Run() override {
    PerIsolateData* data = PerIsolateData::Get(isolate_);
    if (!data->IsTimerActive(id_)) return;
    HandleScope scope(isolate_);
    Local<Context> context = context_.Get(isolate_);
    Local<Function> callback = callback_.Get(isolate_);
    if (!ShouldRunTimers(context)) {
      data->RemoveTimer(id_);
      return;
    }
    CallTimerCallback(isolate_, context, callback, 0, nullptr);
    // The callback may have cleared the interval.
    if (!data->IsTimerActive(id_)) return;
    PostTimerTask(isolate_,
                  std::make_unique<SetIntervalTask>(
                      isolate_, id_, delay_in_seconds_, context, callback),
                  delay_in_seconds_);
  }

 private:
  v8::Isolate* isolate_;
  int id_;
  double delay_in_seconds_;
  v8::Global<v8::Context> context_;
  v8::Global<v8::Function> callback_;
};

class RequestAnimationFrameTask : public v8::Task {
 public:
  RequestAnimationFrameTask(v8::Isolate* isolate, int id,
                            v8::Local<v8::Context> context,
                            v8::Local<v8::Function> callback)
      : isolate_(isolate),
        id_(id),
        context_(isolate, context),
        callback_(isolate, callback) {}

  void Run() override {
    if (!PerIsolateData::Get(isolate_)->RemoveTimer(id_)) return;
    HandleScope scope(isolate_);
    Local<Context> context = context_.Get(isolate_);
    if (!ShouldRunTimers(context)) return;
    // Frame callbacks receive the frame's timestamp.
    Local<Value> timestamp = v8::Number::New(isolate_, Shell::GetTimestamp());
    CallTimerCallback(isolate_, context, callback_.Get(isolate_), 1,
                      &timestamp);
  }

 private:
  v8::Isolate* isolate_;
  int id_;
  v8::Global<v8::Context> context_;
  v8::Global<v8::Function> callback_;
};

}  // namespace

void Shell::SetTimeout(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  info.GetReturnValue().Set(v8::Number::New(isolate, 0));
  if (info.Length() == 0 || !info[0]->IsFunction()) return;
  Local<Function> callback = info[0].As<Function>();
  Local<Context> context = isolate->GetCurrentContext();
  int id = PerIsolateData::Get(isolate)->AddTimer();
  PostTimerTask(
      isolate, std::make_unique<SetTimeoutTask>(isolate, id, context, callback),
      TimerDelayInSeconds(info));
  info.GetReturnValue().Set(id);
}

void Shell::SetInterval(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  info.GetReturnValue().Set(v8::Number::New(isolate, 0));
  if (info.Length() == 0 || !info[0]->IsFunction()) return;
  Local<Function> callback = info[0].As<Function>();
  Local<Context> context = isolate->GetCurrentContext();
  int id = PerIsolateData::Get(isolate)->AddTimer();
  double delay_in_seconds = TimerDelayInSeconds(info);
  PostTimerTask(isolate,
                std::make_unique<SetIntervalTask>(isolate, id, delay_in_seconds,
                                                  context, callback),
                delay_in_seconds);
  info.GetReturnValue().Set(id);
}

void Shell::RequestAnimationFrame(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  info.GetReturnValue().Set(v8::Number::New(isolate, 0));
  if (info.Length() == 0 || !info[0]->IsFunction()) return;
  Local<Function> callback = info[0].As<Function>();
  Local<Context> context = isolate->GetCurrentContext();
  int id = PerIsolateData::Get(isolate)->AddTimer();
  // There are no frames: the callback runs like a timer without delay.
  PostTimerTask(isolate,
                std::make_unique<RequestAnimationFrameTask>(isolate, id,
                                                            context, callback),
                0);
  info.GetReturnValue().Set(id);
}

// Also clearInterval() and cancelAnimationFrame().
void Shell::ClearTimeout(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  if (info.Length() == 0 || !info[0]->IsNumber()) return;
  PerIsolateData::Get(isolate)->RemoveTimer(
      info[0]->Int32Value(isolate->GetCurrentContext()).FromMaybe(0));
}

namespace {

// Mock DOM tasks that have not run yet. Delayed tasks do not keep the
// message loop going by themselves.
std::atomic<int> g_pending_mock_dom_tasks{0};

class MockDOMTask : public v8::Task {
 public:
  MockDOMTask(Isolate* isolate, std::function<void()> task)
      : isolate_(isolate), task_(std::move(task)) {
    ++g_pending_mock_dom_tasks;
  }
  ~MockDOMTask() override { --g_pending_mock_dom_tasks; }
  void Run() override {
    task_();
    // Tasks posted by the mock DOM can queue microtasks without entering JS.
    isolate_->PerformMicrotaskCheckpoint();
  }

 private:
  Isolate* isolate_;
  std::function<void()> task_;
};

}  // namespace

void Shell::PostMockDOMTask(Isolate* isolate, std::function<void()> task,
                            double delay_in_seconds) {
  g_platform->GetForegroundTaskRunner(isolate)->PostDelayedTask(
      std::make_unique<MockDOMTask>(isolate, std::move(task)),
      delay_in_seconds);
}

bool Shell::UseMockDOM() {
  // Workers get plain d8 globals; the mock DOM lives on the main isolate.
  return options.mock_dom && Worker::GetCurrentWorker() == nullptr;
}

bool Shell::HasPendingMockDOMWork(Isolate* isolate) {
  return g_pending_mock_dom_tasks > 0 ||
         PerIsolateData::Get(isolate)->HasActiveTimers();
}

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
void Shell::GetContinuationPreservedEmbedderData(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  Local<Data> data = isolate->GetContinuationPreservedEmbedderData();
  DCHECK(!data.IsEmpty());
  if (!data->IsValue()) {
    data = Undefined(isolate);
  }
  DCHECK(!data.IsEmpty());
  info.GetReturnValue().Set(Local<Value>::Cast(data));
}
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

void Shell::GetExtrasBindingObject(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Local<Context> context = info.GetIsolate()->GetCurrentContext();
  info.GetReturnValue().Set(context->GetExtrasBindingObject());
}

bool Shell::ReadCodeTypeAndArguments(
    const v8::FunctionCallbackInfo<v8::Value>& info, int index,
    CodeType* code_type, Local<Value>* arguments) {
  Isolate* isolate = info.GetIsolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  if (info.Length() > index && info[index]->IsObject()) {
    Local<Object> object = info[index].As<Object>();
    Local<Context> context = isolate->GetCurrentContext();
    Local<Value> value;
    if (!TryGetValue(isolate, context, object, "type").ToLocal(&value)) {
      if (i_isolate->has_exception()) return false;
      *code_type = CodeType::kNone;
      return true;
    }
    if (!value->IsString()) {
      *code_type = CodeType::kInvalid;
      return true;
    }
    Local<String> worker_type_string =
        value->ToString(context).ToLocalChecked();
    String::Utf8Value str(isolate, worker_type_string);
    if (strcmp("classic", *str) == 0) {
      *code_type = CodeType::kFileName;
    } else if (strcmp("string", *str) == 0) {
      *code_type = CodeType::kString;
    } else if (strcmp("function", *str) == 0) {
      *code_type = CodeType::kFunction;
    } else {
      *code_type = CodeType::kInvalid;
    }
    if (arguments != nullptr) {
      if (!TryGetValue(isolate, context, object, "arguments")
               .ToLocal(arguments)) {
        if (i_isolate->has_exception()) return false;
      }
    }
  } else {
    *code_type = CodeType::kNone;
  }
  return true;
}

bool Shell::FunctionAndArgumentsToString(Local<Function> function,
                                         Local<Value> arguments,
                                         Local<String>* source,
                                         Isolate* isolate) {
  Local<Context> context = isolate->GetCurrentContext();
  MaybeLocal<String> maybe_function_string =
      function->FunctionProtoToString(context);
  Local<String> function_string;
  if (!maybe_function_string.ToLocal(&function_string)) {
    ThrowError(isolate, "Failed to convert function to string");
    return false;
  }
  *source = String::NewFromUtf8Literal(isolate, "(");
  *source = String::Concat(isolate, *source, function_string);
  if (source->IsEmpty()) {
    ThrowError(isolate, "String limit exceeded");
    return false;
  }
  Local<String> middle = String::NewFromUtf8Literal(isolate, ")(");
  *source = String::Concat(isolate, *source, middle);
  if (source->IsEmpty()) {
    ThrowError(isolate, "String limit exceeded");
    return false;
  }
  if (!arguments.IsEmpty() && !arguments->IsUndefined()) {
    if (!arguments->IsArray()) {
      ThrowError(isolate, "'arguments' must be an array");
      return false;
    }
    Local<String> comma = String::NewFromUtf8Literal(isolate, ",");
    Local<Array> array = arguments.As<Array>();
    for (uint32_t i = 0; i < array->Length(); ++i) {
      if (i > 0) {
        *source = String::Concat(isolate, *source, comma);
        if (source->IsEmpty()) {
          ThrowError(isolate, "String limit exceeded");
          return false;
        }
      }
      MaybeLocal<Value> maybe_argument = array->Get(context, i);
      Local<Value> argument;
      if (!maybe_argument.ToLocal(&argument)) {
        ThrowError(isolate, "Failed to get argument");
        return false;
      }
      if (!argument->IsObject() && !argument->IsPrimitive()) {
        ThrowError(isolate,
                   "Invalid argument, must be a JSON-serializable object");
        return false;
      }
      Local<String> argument_string;
      if (!JSON::Stringify(context, argument).ToLocal(&argument_string)) {
        ThrowError(isolate, "Failed to convert argument to string");
        return false;
      }
      *source = String::Concat(isolate, *source, argument_string);
      if (source->IsEmpty()) {
        ThrowError(isolate, "String limit exceeded");
        return false;
      }
    }
  }
  Local<String> suffix = String::NewFromUtf8Literal(isolate, ")");
  *source = String::Concat(isolate, *source, suffix);
  if (source->IsEmpty()) {
    ThrowError(isolate, "String limit exceeded");
    return false;
  }
  return true;
}

// ReadSource() supports reading source code through `info[index]` as specified
// by the `default_type` or an optional options bag provided in `info[index+1]`
// (e.g. `options={type: 'code_type', arguments:[...]}`).
MaybeLocal<String> Shell::ReadSource(
    const v8::FunctionCallbackInfo<v8::Value>& info, int index,
    CodeType default_type) {
  CodeType code_type;
  Local<Value> arguments;
  if (!ReadCodeTypeAndArguments(info, index + 1, &code_type, &arguments)) {
    return MaybeLocal<String>();
  }

  Isolate* isolate = info.GetIsolate();
  Local<String> source;
  if (code_type == CodeType::kNone) {
    code_type = default_type;
  }
  switch (code_type) {
    case CodeType::kFunction:
      if (!info[index]->IsFunction()) {
        return MaybeLocal<String>();
      }
      // Source: ( function_to_string )( params )
      if (!FunctionAndArgumentsToString(info[index].As<Function>(), arguments,
                                        &source, isolate)) {
        return MaybeLocal<String>();
      }
      break;
    case CodeType::kFileName: {
      if (!info[index]->IsString()) {
        return MaybeLocal<String>();
      }
      String::Utf8Value filename(isolate, info[index]);
      if (!Shell::ReadFile(isolate, *filename).ToLocal(&source)) {
        return MaybeLocal<String>();
      }
      break;
    }
    case CodeType::kString:
      if (!info[index]->IsString()) {
        return MaybeLocal<String>();
      }
      source = info[index].As<String>();
      break;
    case CodeType::kNone:
    case CodeType::kInvalid:
      return MaybeLocal<String>();
  }
  return source;
}

void Shell::WorkerNew(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  if (info.Length() < 1 || (!info[0]->IsString() && !info[0]->IsFunction())) {
    ThrowError(isolate, "1st argument must be a string or a function");
    return;
  }

  Local<String> source;
  if (!ReadSource(info, 0, CodeType::kFileName).ToLocal(&source)) {
    if (reinterpret_cast<i::Isolate*>(isolate)->has_exception()) return;
    ThrowError(isolate, "Invalid argument");
    return;
  }

  if (!info.IsConstructCall()) {
    ThrowError(isolate, "Worker must be constructed with new");
    return;
  }

  // Initialize the embedder field to 0; if we return early without
  // creating a new Worker (because the main thread is terminating) we can
  // early-out from the instance calls.
  info.This()->SetInternalField(0, v8::Integer::New(isolate, 0));

  {
    // Don't allow workers to create more workers if the main thread
    // is waiting for existing running workers to terminate.
    i::ParkedMutexGuard lock_guard(
        reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate(),
        workers_mutex_.Pointer());
    if (!allow_new_workers_) return;

    String::Utf8Value script(isolate, source);
    if (!*script || script.length() > String::kMaxLength) {
      ThrowError(isolate, "Can't get worker script");
      return;
    }

    // The C++ worker object's lifetime is shared between the
    // CppGCManaged<Worker> object on the heap, which the JavaScript object
    // points to, and an internal std::shared_ptr in the worker thread itself.
    auto worker = std::make_shared<Worker>(isolate, *script);
    i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
    const size_t kWorkerSizeEstimate = 4 * 1024 * 1024;  // stack + heap.
    i::DirectHandle<i::Object> managed =
        i::CppGCManaged<Worker>::Create(i_isolate, kWorkerSizeEstimate, worker);
    info.This()->SetInternalField(0, Utils::ToLocal(managed));
    base::Thread::Priority priority =
        options.apply_priority ? base::Thread::Priority::kUserBlocking
                               : base::Thread::Priority::kDefault;
    if (!Worker::StartWorkerThread(isolate, worker, priority)) {
      ThrowError(isolate, "Can't start thread");
      return;
    }
    PerIsolateData::Get(isolate)->RegisterWorker(worker);
  }
}

void Shell::WorkerPostMessage(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);

  if (info.Length() < 1) {
    ThrowError(isolate, "Invalid argument");
    return;
  }

  i::CppGCManaged<Worker>::Ptr worker =
      GetWorkerFromInternalField(isolate, info.This());
  if (!worker) {
    return;
  }

  Local<Value> message = info[0];
  Local<Value> transfer =
      info.Length() >= 2 ? info[1] : Undefined(isolate).As<Value>();
  std::unique_ptr<SerializationData> data =
      Shell::SerializeValue(isolate, message, transfer);
  if (data) {
    worker->PostMessage(std::move(data));
  }
}

void Shell::WorkerGetMessage(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  i::CppGCManaged<Worker>::Ptr worker =
      GetWorkerFromInternalField(isolate, info.This());
  if (!worker) {
    return;
  }

  std::unique_ptr<SerializationData> data = worker->GetMessage(isolate);
  if (data) {
    Local<Value> value;
    if (Shell::DeserializeValue(isolate, std::move(data)).ToLocal(&value)) {
      info.GetReturnValue().Set(value);
    }
  }
}

// Task processing one onmessage event received from a Worker.
class OnMessageFromWorkerTask : public v8::Task {
 public:
  OnMessageFromWorkerTask(v8::Isolate* isolate, v8::Local<v8::Context> context,
                          v8::Local<v8::Value> callback,
                          std::unique_ptr<SerializationData> data)
      : isolate_(isolate),
        context_(isolate, context),
        callback_(isolate, callback),
        data_(std::move(data)) {}

  void Run() override {
    HandleScope scope(isolate_);
    Local<Context> context = context_.Get(isolate_);
    Context::Scope context_scope(context);
    MicrotasksScope microtasks_scope(context,
                                     MicrotasksScope::kDoNotRunMicrotasks);

    Local<Object> global = context->Global();

    // Get the message handler.
    Local<Value> onmessage = callback_.Get(isolate_);
    if (!onmessage->IsFunction()) return;
    Local<Function> onmessage_fun = onmessage.As<Function>();

    v8::TryCatch try_catch(isolate_);
    try_catch.SetVerbose(true);
    Local<Value> value;
    if (Shell::DeserializeValue(isolate_, std::move(data_)).ToLocal(&value)) {
      DCHECK(!isolate_->IsExecutionTerminating());
      Local<Object> event = v8::Object::New(isolate_);
      event
          ->CreateDataProperty(
              context,
              String::NewFromUtf8Literal(isolate_, "data",
                                         NewStringType::kInternalized),
              value)
          .ToChecked();
      Local<Value> argv[] = {event};
      MaybeLocal<Value> result = onmessage_fun->Call(context, global, 1, argv);
      USE(result);
    }
  }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Context> context_;
  v8::Global<v8::Value> callback_;
  std::unique_ptr<SerializationData> data_;
};

// Check, on the main thread, whether a worker has any enqueued any message
// events. Workers post this task when posting a message, instead of posting
// OnMessageFromWorkerTask directly, to avoid races between message posting
// and onmessage subscription.
class CheckMessageFromWorkerTask : public v8::Task {
 public:
  CheckMessageFromWorkerTask(v8::Isolate* isolate,
                             std::shared_ptr<Worker> worker)
      : isolate_(isolate), worker_(std::move(worker)) {}

  void Run() override {
    HandleScope scope(isolate_);

    // Get the callback for onmessage events from this worker. It's important to
    // do this here, and not in OnMessageFromWorkerTask, because we may get a
    // CleanUpWorkerTask scheduled before the posted OnMessageFromWorkerTask
    // executes, which will
    auto callback_pair =
        PerIsolateData::Get(isolate_)->GetWorkerOnMessage(worker_);
    // Bail out if there's no callback -- leave the message queue untouched so
    // that we don't lose the messages and can read them with GetMessage later.
    // This is slightly different to browser behaviour, where events can be
    // missed, but it's helpful for d8's GetMessage behaviour.
    if (callback_pair.second.IsEmpty()) return;

    std::unique_ptr<SerializationData> result;
    while ((result = worker_->TryGetMessage())) {
      // Each onmessage callback call is posted as a separate task.
      g_platform->GetForegroundTaskRunner(isolate_)->PostTask(
          std::make_unique<OnMessageFromWorkerTask>(
              isolate_, callback_pair.first, callback_pair.second,
              std::move(result)));
    }
  }

 private:
  v8::Isolate* isolate_;
  std::shared_ptr<Worker> worker_;
};

// Unregister the given isolate from message events from the given worker.
// This must be done before the isolate or worker are destroyed, so that the
// global handles for context and callback are cleaned up correctly -- thus the
// event loop blocks until all workers are unregistered.
class CleanUpWorkerTask : public v8::Task {
 public:
  CleanUpWorkerTask(v8::Isolate* isolate, std::shared_ptr<Worker> worker)
      : isolate_(isolate), worker_(std::move(worker)) {}

  void Run() override {
    PerIsolateData::Get(isolate_)->UnregisterWorker(std::move(worker_));
  }

 private:
  v8::Isolate* isolate_;
  std::shared_ptr<Worker> worker_;
};

void Shell::WorkerOnMessageGetter(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);

  i::CppGCManaged<Worker>::Ptr worker =
      GetWorkerFromInternalField(isolate, info.This());
  if (!worker) {
    return;
  }
  Local<Function> callback =
      PerIsolateData::Get(isolate)
          ->GetWorkerOnMessage(std::move(worker).as_shared_ptr())
          .second;

  if (!callback.IsEmpty()) {
    info.GetReturnValue().Set(callback);
  }
}

void Shell::WorkerOnMessageSetter(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);

  if (info.Length() < 1) {
    ThrowError(isolate, "Invalid argument");
    return;
  }

  i::CppGCManaged<Worker>::Ptr worker =
      GetWorkerFromInternalField(isolate, info.This());
  if (!worker) {
    return;
  }

  Local<Value> callback = info[0];
  if (!callback->IsFunction()) return;

  PerIsolateData::Get(isolate)->SubscribeWorkerOnMessage(
      std::move(worker).as_shared_ptr(), isolate->GetCurrentContext(),
      Local<Function>::Cast(callback));
}

void Shell::WorkerTerminate(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  i::CppGCManaged<Worker>::Ptr worker =
      GetWorkerFromInternalField(isolate, info.This());
  if (!worker) return;
  worker->Terminate();
}

void Shell::WorkerTerminateAndWait(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  i::CppGCManaged<Worker>::Ptr worker =
      GetWorkerFromInternalField(isolate, info.This());
  if (!worker) {
    return;
  }

  reinterpret_cast<i::Isolate*>(isolate)
      ->main_thread_local_isolate()
      ->ExecuteMainThreadWhileParked(
          [worker = std::move(worker)](const i::ParkedScope& parked) mutable {
            worker->TerminateAndWaitForThread(parked);
          });
}

void Shell::QuitOnce(v8::FunctionCallbackInfo<v8::Value>* info) {
  Isolate* isolate = info->GetIsolate();
  int exit_code =
      (*info)[0]->Int32Value(isolate->GetCurrentContext()).FromMaybe(0);
  ResetOnProfileEndListener(isolate);

  // As we exit the process anyway, we do not dispose the platform and other
  // global data and manually unlock to quell DCHECKs. Other isolates might
  // still be running, so disposing here can cause them to crash.
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  if (i_isolate->thread_manager()->IsLockedByCurrentThread()) {
    i_isolate->thread_manager()->Unlock();
  }

  // When disposing the shared space isolate, the workers (client isolates) need
  // to be terminated first.
  if (i_isolate->is_shared_space_isolate()) {
    i_isolate->main_thread_local_isolate()->ExecuteMainThreadWhileParked(
        [](const i::ParkedScope& parked) { WaitForRunningWorkers(parked); });
  }

  // Reset thread-locals here only after stopping workers. They are still used
  // e.g. during heap verification in shared GCs.
  isolate->Exit();

  OnExit(isolate, false);
  base::OS::ExitProcess(exit_code);
}

namespace {

bool SkipTerminationForFuzzing() {
  // Triggering termination from JS can cause some non-determinism thus we
  // skip it for correctness fuzzing.
  if (i::v8_flags.correctness_fuzzer_suppressions) return true;
  // Termination also currently breaks Fuzzilli's REPRL mechanism as the
  // scheduled termination will prevent the next testcase sent by Fuzzilli from
  // being processed. This will in turn desynchronize the communication
  // between d8 and Fuzzilli, leading to a crash.
  if (fuzzilli_reprl) return true;
  // --bundle-reprl runs the parts of a bundle in the same way as REPRL runs
  // testcases, so it skips termination too.
  if (Shell::options.bundle_reprl) return true;
  return false;
}

}  // namespace

void Shell::TerminateNow(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  if (SkipTerminationForFuzzing()) return;
  auto v8_isolate = info.GetIsolate();
  if (!v8_isolate->IsExecutionTerminating()) {
    // Force a termination exception for immediate termination.
    i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(v8_isolate);
    i_isolate->TerminateExecution();
  }
}

void Shell::ScheduleTermination(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  if (SkipTerminationForFuzzing()) return;
  auto v8_isolate = info.GetIsolate();
  // Schedule a termination request, handled by an interrupt later.
  if (!v8_isolate->IsExecutionTerminating()) v8_isolate->TerminateExecution();
}

void Shell::Quit(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  base::CallOnce(&quit_once_, &QuitOnce,
                 const_cast<v8::FunctionCallbackInfo<v8::Value>*>(&info));
}

void Shell::Version(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  info.GetReturnValue().Set(
      String::NewFromUtf8(info.GetIsolate(), V8::GetVersion())
          .ToLocalChecked());
}

void Shell::ReportException(Isolate* isolate, Local<v8::Message> message,
                            Local<v8::Value> exception_obj) {
  HandleScope handle_scope(isolate);
  Local<Context> context = isolate->GetCurrentContext();
  std::optional<Context::Scope> context_scope;
  if (context.IsEmpty()) {
    context = Local<Context>::New(isolate, evaluation_context_);
    context_scope.emplace(context);
  }
  if (Utils::OpenDirectHandle(*context)->IsDetached()) return;

  // Exception reporting shouldn't recursively trigger exception reporting, so
  // wrap in a TryCatch.
  TryCatch try_catch(isolate);
  try_catch.SetVerbose(false);

  // Light-weight onerror event handling, similar to that in
  // https://html.spec.whatwg.org/multipage/webappapis.html#report-an-exception
  //
  // TODO(leszeks): Really onerror should be an accessor that sets a proper
  // event handler, add this if we ever actually need it.
  Local<String> onerror_name = String::NewFromUtf8Literal(isolate, "onerror");
  Local<Value> onerror;
  if (context->Global()->Get(context, onerror_name).ToLocal(&onerror) &&
      onerror->IsFunction()) {
    Local<Function> fun = Local<Function>::Cast(onerror);
    Local<Value> message_val = v8::Undefined(isolate);
    Local<Value> source_val = v8::Undefined(isolate);
    Local<Value> lineno_val = v8::Undefined(isolate);
    Local<Value> colno_val = v8::Undefined(isolate);
    if (!message.IsEmpty()) {
      message_val = message->Get();
      source_val = message->GetScriptOrigin().ResourceName();
      lineno_val = v8::Integer::New(
          isolate, message->GetLineNumber(context).FromMaybe(0));
      colno_val = v8::Integer::New(
          isolate, message->GetStartColumn(context).FromMaybe(0) + 1);
    }
    Local<Value> args[] = {message_val, source_val, lineno_val, colno_val,
                           exception_obj};
    Local<Value> result;
    if (fun->Call(context, context->Global(), 5, args).ToLocal(&result)) {
      if (result->IsTrue()) {
        return;
      }
    }
  }

  if (isolate->IsExecutionTerminating()) return;
  try_catch.Reset();

  // Converts a V8 value to a C string.
  auto ToCString = [](const v8::String::Utf8Value& value) {
    return *value ? *value : "<string conversion failed>";
  };

  // Stringify the exception explicitly. Constructing the Utf8Value below would
  // do this implicitly, but exception_obj may carry a user toString that
  // terminates execution (or throws); doing it here lets us bail before
  // re-entering V8 for the message conversions further down.
  Local<String> exception_str;
  if (!exception_obj->ToString(context).ToLocal(&exception_str)) return;
  v8::String::Utf8Value exception(isolate, exception_str);
  const char* exception_string = ToCString(exception);
  if (message.IsEmpty()) {
    // V8 didn't provide any extra information about this error; just
    // print the exception.
    printf("%s\n", exception_string);
  } else if (message->GetScriptOrigin().Options().IsWasm()) {
    // Print wasm-function[(function index)]:(offset): (message).
    int function_index = message->GetWasmFunctionIndex();
    int offset = message->GetStartColumn(context).FromJust();
    printf("wasm-function[%d]:0x%x: %s\n", function_index, offset,
           exception_string);
  } else {
    // Print (filename):(line number): (message).
    v8::String::Utf8Value filename(isolate,
                                   message->GetScriptOrigin().ResourceName());
    const char* filename_string = ToCString(filename);
    int linenum = message->GetLineNumber(context).FromMaybe(-1);
    printf("%s:%i: %s\n", filename_string, linenum, exception_string);
    Local<String> sourceline;
    if (message->GetSourceLine(context).ToLocal(&sourceline)) {
      // Print line of source code.
      v8::String::Utf8Value sourcelinevalue(isolate, sourceline);
      const char* sourceline_string = ToCString(sourcelinevalue);
      printf("%s\n", sourceline_string);
      // Print wavy underline (GetUnderline is deprecated).
      int start = message->GetStartColumn(context).FromJust();
      for (int i = 0; i < start; i++) {
        printf(" ");
      }
      int end = message->GetEndColumn(context).FromJust();
      for (int i = start; i < end; i++) {
        printf("^");
      }
      printf("\n");
    }
  }
  Local<Value> stack_trace_string;
  if (v8::TryCatch::StackTrace(context, exception_obj)
          .ToLocal(&stack_trace_string) &&
      stack_trace_string->IsString()) {
    v8::String::Utf8Value stack_trace(isolate, stack_trace_string.As<String>());
    printf("%s\n", ToCString(stack_trace));
  }
  printf("\n");
}

void Shell::ReportException(v8::Isolate* isolate,
                            const v8::TryCatch& try_catch) {
  if (isolate->IsExecutionTerminating()) {
    printf("Got Execution Termination Exception\n");
  } else {
    ReportException(isolate, try_catch.Message(), try_catch.Exception());
  }
}

void Counter::Bind(const char* name, bool is_histogram) {
  base::OS::StrNCpy(name_, kMaxNameSize, name, kMaxNameSize);
  // Explicitly null-terminate, in case {name} is longer than {kMaxNameSize}.
  name_[kMaxNameSize - 1] = '\0';
  is_histogram_ = is_histogram;
}

void Counter::AddSample(int sample) {
  count_.fetch_add(1, std::memory_order_relaxed);
  sample_total_.fetch_add(sample, std::memory_order_relaxed);
}

CounterCollection::CounterCollection() {
  magic_number_ = 0xDEADFACE;
  max_counters_ = kMaxCounters;
  max_name_size_ = Counter::kMaxNameSize;
  counters_in_use_ = 0;
}

Counter* CounterCollection::GetNextCounter() {
  if (counters_in_use_ == kMaxCounters) return nullptr;
  return &counters_[counters_in_use_++];
}

void Shell::MapCounters(v8::Isolate* isolate, const char* name) {
  counters_file_ = base::OS::MemoryMappedFile::create(
      name, sizeof(CounterCollection), &local_counters_);
  void* memory =
      (counters_file_ == nullptr) ? nullptr : counters_file_->memory();
  if (memory == nullptr) {
    printf("Could not map counters file %s\n", name);
    base::OS::ExitProcess(1);
  }
  counters_ = static_cast<CounterCollection*>(memory);
}

Counter* Shell::GetCounter(const char* name, bool is_histogram) {
  Counter* counter = nullptr;
  {
    base::MutexGuard mutex_guard(&counter_mutex_);
    auto map_entry = counter_map_->find(name);
    if (map_entry != counter_map_->end()) {
      counter = map_entry->second;
    }
  }

  if (counter == nullptr) {
    base::MutexGuard mutex_guard(&counter_mutex_);

    counter = (*counter_map_)[name];

    if (counter == nullptr) {
      counter = counters_->GetNextCounter();
      if (counter == nullptr) {
        // Too many counters.
        return nullptr;
      }
      (*counter_map_)[name] = counter;
      counter->Bind(name, is_histogram);
    }
  }

  DCHECK_EQ(is_histogram, counter->is_histogram());
  return counter;
}

int* Shell::LookupCounter(const char* name) {
  Counter* counter = GetCounter(name, false);
  return counter ? counter->ptr() : nullptr;
}

void* Shell::CreateHistogram(const char* name, int min, int max,
                             size_t buckets) {
  return GetCounter(name, true);
}

void Shell::AddHistogramSample(void* histogram, int sample) {
  Counter* counter = reinterpret_cast<Counter*>(histogram);
  counter->AddSample(sample);
}

// Turn a value into a human-readable string.
Local<String> Shell::Stringify(Isolate* isolate, Local<Value> value) {
  v8::Local<v8::Context> context =
      v8::Local<v8::Context>::New(isolate, evaluation_context_);
  if (stringify_function_.IsEmpty()) {
    Local<String> source =
        String::NewFromUtf8(isolate, stringify_source_).ToLocalChecked();
    Local<String> name = String::NewFromUtf8Literal(isolate, "d8-stringify");
    ScriptOrigin origin(name);
    Local<Script> script =
        Script::Compile(context, source, &origin).ToLocalChecked();
    stringify_function_.Reset(
        isolate, script->Run(context).ToLocalChecked().As<Function>());
  }
  Local<Function> fun = Local<Function>::New(isolate, stringify_function_);
  Local<Value> argv[1] = {value};
  v8::TryCatch try_catch(isolate);
  MaybeLocal<Value> result = fun->Call(context, Undefined(isolate), 1, argv);
  if (result.IsEmpty()) return String::Empty(isolate);
  return result.ToLocalChecked().As<String>();
}

void Shell::NodeTypeCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  v8::Isolate* isolate = info.GetIsolate();

  info.GetReturnValue().Set(v8::Number::New(isolate, 1));
}

enum class JSApiInstanceType : uint16_t {
  kGenericApiObject = 0,  // FunctionTemplateInfo::kNoJSApiObjectType.
  kEventTarget,
  kNode,
  kElement,
  kHTMLElement,
  kHTMLDivElement,
};

Local<FunctionTemplate> NewDOMFunctionTemplate(
    Isolate* isolate, JSApiInstanceType instance_type) {
  return FunctionTemplate::New(
      isolate, nullptr, Local<Value>(), Local<Signature>(), 0,
      ConstructorBehavior::kAllow, SideEffectType::kHasSideEffect, nullptr,
      static_cast<uint16_t>(instance_type));
}

Local<FunctionTemplate> Shell::CreateEventTargetTemplate(Isolate* isolate) {
  Local<FunctionTemplate> event_target =
      NewDOMFunctionTemplate(isolate, JSApiInstanceType::kEventTarget);
  return event_target;
}

Local<FunctionTemplate> Shell::CreateNodeTemplates(
    Isolate* isolate, Local<FunctionTemplate> event_target) {
  Local<FunctionTemplate> node =
      NewDOMFunctionTemplate(isolate, JSApiInstanceType::kNode);
  node->Inherit(event_target);

  PerIsolateData* data = PerIsolateData::Get(isolate);
  data->SetDomNodeCtor(node);

  Local<ObjectTemplate> proto_template = node->PrototypeTemplate();
  Local<Signature> signature = v8::Signature::New(isolate, node);
  Local<FunctionTemplate> nodeType = FunctionTemplate::New(
      isolate, NodeTypeCallback, Local<Value>(), signature, 0,
      ConstructorBehavior::kThrow, SideEffectType::kHasSideEffect, nullptr,
      static_cast<uint16_t>(JSApiInstanceType::kGenericApiObject),
      static_cast<uint16_t>(JSApiInstanceType::kElement),
      static_cast<uint16_t>(JSApiInstanceType::kHTMLDivElement));
  nodeType->SetAcceptAnyReceiver(false);
  proto_template->SetAccessorProperty(
      String::NewFromUtf8Literal(isolate, "nodeType"), nodeType);

  Local<FunctionTemplate> element =
      NewDOMFunctionTemplate(isolate, JSApiInstanceType::kElement);
  element->Inherit(node);

  Local<FunctionTemplate> html_element =
      NewDOMFunctionTemplate(isolate, JSApiInstanceType::kHTMLElement);
  html_element->Inherit(element);

  Local<FunctionTemplate> div_element =
      NewDOMFunctionTemplate(isolate, JSApiInstanceType::kHTMLDivElement);
  div_element->Inherit(html_element);

  return div_element;
}

// Note: the result is cached per isolate (see GetOrCreateGlobalTemplate), so
// it must not depend on the context or on state that changes after startup.
Local<ObjectTemplate> Shell::CreateGlobalTemplate(Isolate* isolate) {
  Local<ObjectTemplate> global_template;
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  // With --experimental-mock-dom the global object is a Window, whose template
  // comes from the mock DOM.
  if (UseMockDOM()) global_template = mock_dom::CreateGlobalTemplate(isolate);
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (global_template.IsEmpty()) {
    global_template = ObjectTemplate::New(isolate);
    global_template->Set(Symbol::GetToStringTag(isolate),
                         String::NewFromUtf8Literal(isolate, "global"));
    global_template->Set(isolate, "onerror", v8::Null(isolate));
  }
  Local<FunctionTemplate> version_func_template =
      FunctionTemplate::New(isolate, Version);
  version_func_template->SetAcceptAnyReceiver(false);
  global_template->Set(isolate, "version", version_func_template);

  global_template->Set(isolate, "print", FunctionTemplate::New(isolate, Print));
  global_template->Set(isolate, "printErr",
                       FunctionTemplate::New(isolate, PrintErr));
  global_template->Set(isolate, "write",
                       FunctionTemplate::New(isolate, WriteStdout));
  if (!i::v8_flags.fuzzing) {
    global_template->Set(isolate, "writeFile",
                         FunctionTemplate::New(isolate, WriteFile));
  }
  global_template->Set(isolate, "read",
                       FunctionTemplate::New(isolate, ReadFile));
  global_template->Set(isolate, "readbuffer",
                       FunctionTemplate::New(isolate, ReadBuffer));
  global_template->Set(isolate, "readline",
                       FunctionTemplate::New(isolate, ReadLine));
  global_template->Set(isolate, "load",
                       FunctionTemplate::New(isolate, ExecuteFile));
  global_template->Set(isolate, "setTimeout",
                       FunctionTemplate::New(isolate, SetTimeout));
  global_template->Set(isolate, "setInterval",
                       FunctionTemplate::New(isolate, SetInterval));
  global_template->Set(isolate, "clearTimeout",
                       FunctionTemplate::New(isolate, ClearTimeout));
  global_template->Set(isolate, "clearInterval",
                       FunctionTemplate::New(isolate, ClearTimeout));
  global_template->Set(isolate, "requestAnimationFrame",
                       FunctionTemplate::New(isolate, RequestAnimationFrame));
  global_template->Set(isolate, "cancelAnimationFrame",
                       FunctionTemplate::New(isolate, ClearTimeout));
  global_template->SetIntrinsicDataProperty(
      String::NewFromUtf8Literal(isolate, "queueMicrotask"),
      v8::kGlobalQueueMicrotask, v8::None);

  // Some Emscripten-generated code tries to call 'quit', which in turn would
  // call C's exit(). This would lead to memory leaks, because there is no way
  // we can terminate cleanly then, so we need a way to hide 'quit'.
  if (!options.omit_quit) {
    global_template->Set(isolate, "quit", FunctionTemplate::New(isolate, Quit));
  }
  global_template->Set(isolate, "Realm", Shell::CreateRealmTemplate(isolate));
  global_template->Set(isolate, "performance",
                       Shell::CreatePerformanceTemplate(isolate));
  global_template->Set(isolate, "Worker", Shell::CreateWorkerTemplate(isolate));

  // Prevent fuzzers from creating side effects.
  if (!i::v8_flags.fuzzing) {
    global_template->Set(isolate, "os", Shell::CreateOSTemplate(isolate));
  }
  global_template->Set(isolate, "d8", Shell::CreateD8Template(isolate));

  if (i::v8_flags.expose_async_hooks) {
    global_template->Set(isolate, "async_hooks",
                         Shell::CreateAsyncHookTemplate(isolate));
  }

  return global_template;
}

Local<ObjectTemplate> Shell::GetOrCreateGlobalTemplate(Isolate* isolate) {
  // Creating the global template is fairly expensive compared to the rest of
  // the context setup, e.g. in REPRL mode, which creates a new context for
  // every script. None of the templates depend on the context, so all contexts
  // of an isolate (including realms) share one global template. In particular,
  // all d8.dom objects of an isolate are instances of the same templates (see
  // SetDomNodeCtor), no matter in which context they were created.
  PerIsolateData* data = PerIsolateData::Get(isolate);
  if (data->global_template_.IsEmpty()) {
    data->global_template_.Reset(isolate, CreateGlobalTemplate(isolate));
  }
  return data->global_template_.Get(isolate);
}

void Shell::ChangeDirectoryCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  if (info.Length() != 1) {
    ThrowError(isolate, "chdir() takes one argument");
    return;
  }
  SafeUtf8Value directory(isolate, info[0]);
  if (!directory) return;
  if (!Shell::ChangeWorkingDirectory(*directory, /*print_error=*/false)) {
    ThrowError(isolate, "os.chdir(): Failed to change directory");
    return;
  }
}

Local<ObjectTemplate> Shell::CreateOSTemplate(Isolate* isolate) {
  Local<ObjectTemplate> os_template = ObjectTemplate::New(isolate);
  AddOSMethods(isolate, os_template);
  os_template->Set(isolate, "chdir",
                   FunctionTemplate::New(isolate, ChangeDirectoryCallback));
  os_template->Set(isolate, "name",
                   v8::String::NewFromUtf8Literal(isolate, V8_TARGET_OS_STRING),
                   PropertyAttribute::ReadOnly);
  os_template->Set(
      isolate, "d8Path",
      v8::String::NewFromUtf8(isolate, options.d8_path).ToLocalChecked(),
      PropertyAttribute::ReadOnly);
  return os_template;
}

Local<FunctionTemplate> Shell::CreateWorkerTemplate(Isolate* isolate) {
  Local<FunctionTemplate> worker_fun_template =
      FunctionTemplate::New(isolate, WorkerNew);
  Local<Signature> worker_signature =
      Signature::New(isolate, worker_fun_template);
  worker_fun_template->SetClassName(
      String::NewFromUtf8Literal(isolate, "Worker"));
  worker_fun_template->ReadOnlyPrototype();
  worker_fun_template->PrototypeTemplate()->Set(
      isolate, "terminate",
      FunctionTemplate::New(isolate, WorkerTerminate, Local<Value>(),
                            worker_signature, 0, ConstructorBehavior::kThrow));
  worker_fun_template->PrototypeTemplate()->Set(
      isolate, "terminateAndWait",
      FunctionTemplate::New(isolate, WorkerTerminateAndWait, Local<Value>(),
                            worker_signature, 0, ConstructorBehavior::kThrow));
  worker_fun_template->PrototypeTemplate()->Set(
      isolate, "postMessage",
      FunctionTemplate::New(isolate, WorkerPostMessage, Local<Value>(),
                            worker_signature, 0, ConstructorBehavior::kThrow));
  worker_fun_template->PrototypeTemplate()->Set(
      isolate, "getMessage",
      FunctionTemplate::New(isolate, WorkerGetMessage, Local<Value>(),
                            worker_signature, 0, ConstructorBehavior::kThrow));
  worker_fun_template->PrototypeTemplate()->SetAccessorProperty(
      String::NewFromUtf8(isolate, "onmessage", NewStringType::kInternalized)
          .ToLocalChecked(),
      FunctionTemplate::New(isolate, WorkerOnMessageGetter, Local<Value>(),
                            worker_signature, 0, ConstructorBehavior::kThrow),
      FunctionTemplate::New(isolate, WorkerOnMessageSetter, Local<Value>(),
                            worker_signature, 0, ConstructorBehavior::kThrow));
  worker_fun_template->InstanceTemplate()->SetInternalFieldCount(1);
  return worker_fun_template;
}

Local<ObjectTemplate> Shell::CreateAsyncHookTemplate(Isolate* isolate) {
  Local<ObjectTemplate> async_hooks_templ = ObjectTemplate::New(isolate);
  async_hooks_templ->Set(isolate, "createHook",
                         FunctionTemplate::New(isolate, AsyncHooksCreateHook));
  async_hooks_templ->Set(
      isolate, "executionAsyncId",
      FunctionTemplate::New(isolate, AsyncHooksExecutionAsyncId));
  async_hooks_templ->Set(
      isolate, "triggerAsyncId",
      FunctionTemplate::New(isolate, AsyncHooksTriggerAsyncId));
  return async_hooks_templ;
}

Local<ObjectTemplate> Shell::CreatePerformanceTemplate(Isolate* isolate) {
  Local<ObjectTemplate> performance_template = ObjectTemplate::New(isolate);
  if (i::v8_flags.correctness_fuzzer_suppressions) {
    // Stubs for differential fuzzing.
    performance_template->Set(isolate, "now",
                              FunctionTemplate::New(isolate, PerformanceStub));
    performance_template->Set(isolate, "mark",
                              FunctionTemplate::New(isolate, PerformanceStub));
    performance_template->Set(isolate, "measure",
                              FunctionTemplate::New(isolate, PerformanceStub));
    performance_template->Set(isolate, "measureMemory",
                              FunctionTemplate::New(isolate, PerformanceStub));
  } else {
    performance_template->Set(isolate, "now",
                              FunctionTemplate::New(isolate, PerformanceNow));
    performance_template->Set(isolate, "mark",
                              FunctionTemplate::New(isolate, PerformanceMark));
    performance_template->Set(
        isolate, "measure", FunctionTemplate::New(isolate, PerformanceMeasure));
    performance_template->Set(
        isolate, "measureMemory",
        FunctionTemplate::New(isolate, PerformanceMeasureMemory));
  }
  return performance_template;
}

Local<ObjectTemplate> Shell::CreateRealmTemplate(Isolate* isolate) {
  Local<ObjectTemplate> realm_template = ObjectTemplate::New(isolate);
  realm_template->Set(isolate, "current",
                      FunctionTemplate::New(isolate, RealmCurrent));
  realm_template->Set(isolate, "owner",
                      FunctionTemplate::New(isolate, RealmOwner));
  realm_template->Set(isolate, "global",
                      FunctionTemplate::New(isolate, RealmGlobal));
  realm_template->Set(isolate, "create",
                      FunctionTemplate::New(isolate, RealmCreate));
  realm_template->Set(
      isolate, "createAllowCrossRealmAccess",
      FunctionTemplate::New(isolate, RealmCreateAllowCrossRealmAccess));
  realm_template->Set(isolate, "navigate",
                      FunctionTemplate::New(isolate, RealmNavigate));
  realm_template->Set(isolate, "navigateSameOrigin",
                      FunctionTemplate::New(isolate, RealmNavigateSameOrigin));
  realm_template->Set(isolate, "detachGlobal",
                      FunctionTemplate::New(isolate, RealmDetachGlobal));
  realm_template->Set(isolate, "dispose",
                      FunctionTemplate::New(isolate, RealmDispose));
  realm_template->Set(isolate, "switch",
                      FunctionTemplate::New(isolate, RealmSwitch));
  realm_template->Set(isolate, "eval",
                      FunctionTemplate::New(isolate, RealmEval));
  realm_template->SetNativeDataProperty(
      String::NewFromUtf8Literal(isolate, "shared"), RealmSharedGet,
      RealmSharedSet);
  return realm_template;
}

namespace {

// Getter helper for lazily created function template properties: instantiates
// `templ` in the creation context of the holder, i.e. in the same context in
// which an eagerly instantiated template property would have been created.
// This is not necessarily the current context, e.g. when another realm
// accesses the property first.
void ReturnLazyTemplateFunction(const PropertyCallbackInfo<Value>& info,
                                Local<FunctionTemplate> templ) {
  Isolate* isolate = info.GetIsolate();
  // The holder is an instance of an ObjectTemplate, so it always has a
  // creation context.
  Local<Context> context = info.Holder()->GetCreationContextChecked(isolate);
  Local<Function> function;
  if (templ->GetFunction(context).ToLocal(&function)) {
    info.GetReturnValue().Set(function);
  }
}

}  // namespace

Local<FunctionTemplate> Shell::GetOrCreateTestFastCApiTemplate(
    Isolate* isolate) {
  // CreateTestFastCApiTemplate registers the template as the test API object
  // constructor, which is_fast_c_api_object() checks against. Creating it only
  // once per isolate makes that check consistent for all contexts.
  Local<FunctionTemplate> templ =
      PerIsolateData::Get(isolate)->GetTestApiObjectCtor();
  if (templ.IsEmpty()) templ = CreateTestFastCApiTemplate(isolate);
  return templ;
}

Local<FunctionTemplate> Shell::GetOrCreateLeafInterfaceTypeTemplate(
    Isolate* isolate) {
  PerIsolateData* data = PerIsolateData::Get(isolate);
  if (data->leaf_interface_type_template_.IsEmpty()) {
    data->leaf_interface_type_template_.Reset(
        isolate, CreateLeafInterfaceTypeTemplate(isolate));
  }
  return data->leaf_interface_type_template_.Get(isolate);
}

Local<ObjectTemplate> Shell::CreateD8Template(Isolate* isolate) {
  Local<ObjectTemplate> d8_template = ObjectTemplate::New(isolate);
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (UseMockDOM()) {
    d8_template->Set(isolate, "mockDom",
                     mock_dom::CreateTestingTemplate(isolate));
  }
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  {
    Local<ObjectTemplate> file_template = ObjectTemplate::New(isolate);
    file_template->Set(isolate, "read",
                       FunctionTemplate::New(isolate, Shell::ReadFile));
    file_template->Set(isolate, "execute",
                       FunctionTemplate::New(isolate, Shell::ExecuteFile));
    file_template->Set(isolate, "exists",
                       FunctionTemplate::New(isolate, Shell::FileExists));
#if V8_TARGET_OS_LINUX && V8_ENABLE_WEBASSEMBLY
    // Do not expose under --fuzzing: mapping files O_RDWR with MAP_SHARED
    // allows filesystem side effects and SIGBUS if the file is truncated
    // while mapped (e.g. v8.prof overwritten by console.profileEnd()).
    if (i::v8_flags.wasm_memory_control && !i::v8_flags.fuzzing) {
      file_template->Set(
          isolate, "create_wasm_memory_map_descriptor",
          FunctionTemplate::New(isolate, Shell::CreateWasmMemoryMapDescriptor));
    }
#endif
    d8_template->Set(isolate, "file", file_template);
  }
  {
    Local<ObjectTemplate> log_template = ObjectTemplate::New(isolate);
    log_template->Set(isolate, "getAndStop",
                      FunctionTemplate::New(isolate, LogGetAndStop));

    d8_template->Set(isolate, "log", log_template);
  }
  {
    Local<ObjectTemplate> dom_template = ObjectTemplate::New(isolate);
    Local<FunctionTemplate> event_target =
        Shell::CreateEventTargetTemplate(isolate);
    dom_template->Set(isolate, "EventTarget", event_target);
    dom_template->Set(isolate, "Div",
                      Shell::CreateNodeTemplates(isolate, event_target));
    d8_template->Set(isolate, "dom", dom_template);
  }
  {
    Local<ObjectTemplate> test_template = ObjectTemplate::New(isolate);
    // For different runs of correctness fuzzing the bytecode of a function
    // might get flushed, resulting in spurious errors. With the memory
    // corruption API, in-sandbox state can't be expected to be consistent.
    if (!i::v8_flags.correctness_fuzzer_suppressions &&
        !i::v8_flags.expose_memory_corruption_api) {
      test_template->Set(
          isolate, "verifySourcePositions",
          FunctionTemplate::New(isolate, TestVerifySourcePositions));
    }
    // Correctness fuzzing will attempt to compare results of tests with and
    // without turbo_fast_api_calls, so we don't expose the fast_c_api
    // constructor when --correctness_fuzzer_suppressions is on.
    if (options.expose_fast_api && i::v8_flags.turbo_fast_api_calls &&
        !i::v8_flags.correctness_fuzzer_suppressions) {
      // Instantiating these templates is fairly expensive compared to the rest
      // of the context setup, and most scripts do not use them, so they are
      // only instantiated on first access.
      test_template->SetLazyDataProperty(
          String::NewFromUtf8Literal(isolate, "FastCAPI"),
          [](Local<Name> property, const PropertyCallbackInfo<Value>& info) {
            ReturnLazyTemplateFunction(
                info, GetOrCreateTestFastCApiTemplate(info.GetIsolate()));
          });
      test_template->SetLazyDataProperty(
          String::NewFromUtf8Literal(isolate, "LeafInterfaceType"),
          [](Local<Name> property, const PropertyCallbackInfo<Value>& info) {
            ReturnLazyTemplateFunction(
                info, GetOrCreateLeafInterfaceTypeTemplate(info.GetIsolate()));
          });
    }
    // Allows testing code paths that are triggered when Origin Trials are
    // added in the browser.
    test_template->Set(
        isolate, "installConditionalFeatures",
        FunctionTemplate::New(isolate, Shell::InstallConditionalFeatures));

    test_template->Set(
        isolate, "createInterceptorObject",
        FunctionTemplate::New(isolate, Shell::CreateInterceptorObject));
    test_template->Set(
        isolate, "createAccessCheckedObject",
        FunctionTemplate::New(isolate, Shell::CreateAccessCheckedObject));
    test_template->Set(
        isolate, "createAccessCheckedInterceptorObject",
        FunctionTemplate::New(isolate,
                              Shell::CreateAccessCheckedInterceptorObject));
    test_template->Set(isolate, "setAccessPolicy",
                       FunctionTemplate::New(isolate, Shell::SetAccessPolicy));

    d8_template->Set(isolate, "test", test_template);
  }
  {
    Local<ObjectTemplate> promise_template = ObjectTemplate::New(isolate);
    promise_template->Set(
        isolate, "setHooks",
        FunctionTemplate::New(isolate, SetPromiseHooks, Local<Value>(),
                              Local<Signature>(), 4));
    d8_template->Set(isolate, "promise", promise_template);
  }
  {
    Local<ObjectTemplate> debugger_template = ObjectTemplate::New(isolate);
    debugger_template->Set(
        isolate, "enable",
        FunctionTemplate::New(isolate, EnableDebugger, Local<Value>(),
                              Local<Signature>(), 0));
    debugger_template->Set(
        isolate, "disable",
        FunctionTemplate::New(isolate, DisableDebugger, Local<Value>(),
                              Local<Signature>(), 0));
    d8_template->Set(isolate, "debugger", debugger_template);
  }
  {
    Local<ObjectTemplate> serializer_template = ObjectTemplate::New(isolate);
    serializer_template->Set(
        isolate, "serialize",
        FunctionTemplate::New(isolate, SerializerSerialize));
    serializer_template->Set(
        isolate, "deserialize",
        FunctionTemplate::New(isolate, SerializerDeserialize, Local<Value>(),
                              Local<Signature>(), 1));
    d8_template->Set(isolate, "serializer", serializer_template);
  }
#if V8_ENABLE_WEBASSEMBLY
  {
    Local<ObjectTemplate> wasm_template = ObjectTemplate::New(isolate);
    wasm_template->Set(isolate, "serializeModule",
                       FunctionTemplate::New(isolate, WasmSerializeModule));
    wasm_template->Set(isolate, "deserializeModule",
                       FunctionTemplate::New(isolate, WasmDeserializeModule));
    d8_template->Set(isolate, "wasm", wasm_template);
  }
#endif  // V8_ENABLE_WEBASSEMBLY
  {
    Local<ObjectTemplate> profiler_template = ObjectTemplate::New(isolate);
    profiler_template->Set(
        isolate, "setOnProfileEndListener",
        FunctionTemplate::New(isolate, ProfilerSetOnProfileEndListener));
    profiler_template->Set(
        isolate, "triggerSample",
        FunctionTemplate::New(isolate, ProfilerTriggerSample));
    d8_template->Set(isolate, "profiler", profiler_template);
  }
  {
    Local<ObjectTemplate> constants_template = ObjectTemplate::New(isolate);
    if (!i::v8_flags.correctness_fuzzer_suppressions) {
      // Don't expose these constants in differential-fuzzing builds as they
      // differ with lower-limits mode.
      constants_template->Set(
          String::NewFromUtf8Literal(isolate, "maxFixedArrayCapacity",
                                     NewStringType::kInternalized),
          Number::New(isolate, i::kMaxFixedArrayCapacity));
      constants_template->Set(
          String::NewFromUtf8Literal(isolate, "maxFastArrayLength",
                                     NewStringType::kInternalized),
          Number::New(isolate, i::JSArray::kMaxFastArrayLength));
    }
    d8_template->Set(isolate, "constants", constants_template);
  }
#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  d8_template->Set(
      isolate, "getContinuationPreservedEmbedderDataViaAPIForTesting",
      FunctionTemplate::New(isolate, GetContinuationPreservedEmbedderData));
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  d8_template->Set(isolate, "terminateNow",
                   FunctionTemplate::New(isolate, TerminateNow));
  d8_template->Set(isolate, "terminate",
                   FunctionTemplate::New(isolate, ScheduleTermination));
  d8_template->Set(isolate, "getExtrasBindingObject",
                   FunctionTemplate::New(isolate, GetExtrasBindingObject));
  if (!options.omit_quit) {
    d8_template->Set(isolate, "quit", FunctionTemplate::New(isolate, Quit));
  }
  return d8_template;
}

static void PrintMessageCallback(Local<Message> message, Local<Value> error) {
  Isolate* isolate = Isolate::GetCurrent();
  switch (message->ErrorLevel()) {
    case v8::Isolate::kMessageWarning:
    case v8::Isolate::kMessageLog:
    case v8::Isolate::kMessageInfo:
    case v8::Isolate::kMessageDebug: {
      break;
    }

    case v8::Isolate::kMessageError: {
      Shell::ReportException(isolate, message, error);
      return;
    }

    default: {
      UNREACHABLE();
    }
  }
  // Converts a V8 value to a C string.
  auto ToCString = [](const v8::String::Utf8Value& value) {
    return *value ? *value : "<string conversion failed>";
  };
  v8::String::Utf8Value msg(isolate, message->Get());
  const char* msg_string = ToCString(msg);
  // Print (filename):(line number): (message).
  v8::String::Utf8Value filename(isolate,
                                 message->GetScriptOrigin().ResourceName());
  const char* filename_string = ToCString(filename);
  Maybe<int> maybeline = message->GetLineNumber(isolate->GetCurrentContext());
  int linenum = maybeline.IsJust() ? maybeline.FromJust() : -1;
  printf("%s:%i: %s\n", filename_string, linenum, msg_string);
}

void Shell::PromiseRejectCallback(v8::PromiseRejectMessage data) {
  if (options.ignore_unhandled_promises) return;
  v8::Local<v8::Promise> promise = data.GetPromise();
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  PerIsolateData* isolate_data = PerIsolateData::Get(isolate);

  if (data.GetEvent() == v8::kPromiseHandlerAddedAfterReject) {
    isolate_data->RemoveUnhandledPromise(promise);
    return;
  }

  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  bool capture_exceptions =
      i_isolate->get_capture_stack_trace_for_uncaught_exceptions();
  isolate->SetCaptureStackTraceForUncaughtExceptions(true);
  v8::Local<Value> exception = data.GetValue();
  v8::Local<Message> message;
  // Assume that all objects are stack-traces.
  if (exception->IsObject()) {
    message = v8::Exception::CreateMessage(isolate, exception);
  }
  if (!exception->IsNativeError() &&
      (message.IsEmpty() || message->GetStackTrace().IsEmpty())) {
    // If there is no real Error object, manually create a stack trace.
    exception = v8::Exception::Error(
        v8::String::NewFromUtf8Literal(isolate, "Unhandled Promise."));
    message = Exception::CreateMessage(isolate, exception);
  }
  isolate->SetCaptureStackTraceForUncaughtExceptions(capture_exceptions);

  isolate_data->AddUnhandledPromise(promise, message, exception);
}

void Shell::InitializeMainThreadCounters(Isolate* isolate) {
  {
    base::MutexGuard mutex_guard(&counter_mutex_);
    counter_map_->clear();
  }
  if (i::v8_flags.map_counters[0] != '\0') {
    MapCounters(isolate, i::v8_flags.map_counters);
  }
  InitializeDefaultCounters(isolate);
}

void Shell::InitializeDefaultCounters(Isolate* v8_isolate) {
  if (!options.dump_counters && !options.dump_counters_nvp) return;
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(v8_isolate);
  auto counters = i_isolate->counters();
  // Force-initialize common counters that are used in our benchmarks
  // and thus should always be printed if --dump-counters is used.
  counters->deopts()->Get();
  counters->maps_created()->Get();
}

void Shell::Initialize(Isolate* isolate, D8Console* console,
                       bool isOnMainThread) {
  if (!options.can_block) isolate->SetAllowAtomicsWait(false);

  isolate->SetPromiseRejectCallback(PromiseRejectCallback);
  isolate->SetWasmAsyncResolvePromiseCallback(
      D8WasmAsyncResolvePromiseCallback);
  if (isOnMainThread) {
    InitializeMainThreadCounters(isolate);
  }

  // Disable default message reporting.
  isolate->AddMessageListenerWithErrorLevel(
      PrintMessageCallback,
      v8::Isolate::kMessageError | v8::Isolate::kMessageWarning |
          v8::Isolate::kMessageInfo | v8::Isolate::kMessageDebug |
          v8::Isolate::kMessageLog);

  isolate->SetHostImportModuleDynamicallyCallback(
      Shell::HostImportModuleDynamically);
  isolate->SetHostImportModuleWithPhaseDynamicallyCallback(
      Shell::HostImportModuleWithPhaseDynamically);
  isolate->SetHostInitializeImportMetaObjectCallback(
      Shell::HostInitializeImportMetaObject);
  isolate->SetHostCreateShadowRealmContextCallback(
      Shell::HostCreateShadowRealmContext);

  debug::SetConsoleDelegate(isolate, console);
}

Local<String> Shell::WasmLoadSourceMapCallback(Isolate* isolate,
                                               const char* path) {
  MaybeLocal<String> result = Shell::ReadFile(isolate, path, false);
  if (result.IsEmpty()) {
    fprintf(stderr, "Error loading Wasm source map file '%s'\n", path);
    return Local<String>();
  }
  return result.ToLocalChecked();
}

MaybeLocal<Context> Shell::CreateEvaluationContext(Isolate* isolate) {
  // This needs to be a critical section since this is not thread-safe
  i::ParkedMutexGuard lock_guard(
      reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate(),
      context_mutex_.Pointer());
  // Initialize the global objects
  Local<ObjectTemplate> global_template = GetOrCreateGlobalTemplate(isolate);
  EscapableHandleScope handle_scope(isolate);
  Local<Context> context = Context::New(isolate, nullptr, global_template);
  if (context.IsEmpty()) {
    DCHECK(isolate->IsExecutionTerminating());
    return {};
  }
  if (i::v8_flags.perf_prof_annotate_wasm ||
      i::v8_flags.vtune_prof_annotate_wasm) {
    isolate->SetWasmLoadSourceMapCallback(Shell::WasmLoadSourceMapCallback);
  }
  InitializeModuleEmbedderData(context);
  Context::Scope scope(context);
  if (options.include_arguments) {
    const std::vector<const char*>& args = options.arguments;
    int size = static_cast<int>(args.size());
    Local<Array> array = Array::New(isolate, size);
    for (int i = 0; i < size; i++) {
      Local<String> arg =
          v8::String::NewFromUtf8(isolate, args[i]).ToLocalChecked();
      Local<Number> index = v8::Number::New(isolate, i);
      array->Set(context, index, arg).FromJust();
    }
    Local<String> name = String::NewFromUtf8Literal(
        isolate, "arguments", NewStringType::kInternalized);
    context->Global()->Set(context, name, array).FromJust();
  }
  {
    // setup console global.
    Local<String> name = String::NewFromUtf8Literal(
        isolate, "console", NewStringType::kInternalized);
    Local<Value> console =
        context->GetExtrasBindingObject()->Get(context, name).ToLocalChecked();
    context->Global()->Set(context, name, console).FromJust();
  }
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  if (options.memory_corruption_via_watchpoints) {
    DCHECK(i::v8_flags.expose_memory_corruption_api);
    // The global "Sandbox" object is installed in src/sandbox/testing.cc via
    // `SandboxTesting::InstallMemoryCorruptionApi`. We add another method to
    // it with a callback implemented in hardware-watchpoints.cc.
    Local<Object> sandbox_object =
        context->Global()
            ->Get(context,
                  String::NewFromUtf8Literal(isolate, "Sandbox",
                                             NewStringType::kInternalized))
            .ToLocalChecked()
            .As<Object>();
    Local<FunctionTemplate> templ = FunctionTemplate::New(
        isolate, SetHardwareWatchpointCallback, {}, {}, 0,
        ConstructorBehavior::kThrow, SideEffectType::kHasSideEffect);
    Local<Function> function = templ->GetFunction(context).ToLocalChecked();
    CHECK(sandbox_object
              ->Set(context,
                    String::NewFromUtf8Literal(isolate,
                                               "markForCorruptionOnAccess",
                                               NewStringType::kInternalized),
                    function)
              .FromMaybe(false));
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (UseMockDOM()) mock_dom::InitializeContext(isolate, context);
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM

  return handle_scope.Escape(context);
}

namespace {
int LineFromOffset(Local<debug::Script> script, int offset) {
  debug::Location location = script->GetSourceLocation(offset);
  return location.GetLineNumber();
}

void WriteLcovDataForRange(std::vector<uint32_t>* lines, int start_line,
                           int end_line, uint32_t count) {
  // Ensure space in the array.
  lines->resize(std::max(static_cast<size_t>(end_line + 1), lines->size()), 0);
  // Boundary lines could be shared between two functions with different
  // invocation counts. Take the maximum.
  (*lines)[start_line] = std::max((*lines)[start_line], count);
  (*lines)[end_line] = std::max((*lines)[end_line], count);
  // Invocation counts for non-boundary lines are overwritten.
  for (int k = start_line + 1; k < end_line; k++) (*lines)[k] = count;
}

void WriteLcovDataForNamedRange(std::ostream& sink,
                                std::vector<uint32_t>* lines,
                                const std::string& name, int start_line,
                                int end_line, uint32_t count) {
  WriteLcovDataForRange(lines, start_line, end_line, count);
  sink << "FN:" << start_line + 1 << "," << name << std::endl;
  sink << "FNDA:" << count << "," << name << std::endl;
}
}  // namespace

#if V8_ENABLE_WEBASSEMBLY
void WriteWasmLcovData(v8::Isolate* isolate, const char* file) {
  HandleScope handle_scope(isolate);
  debug::Coverage coverage = debug::Coverage::CollectWasmData(isolate);

#if defined(V8_OS_WIN)
  constexpr size_t kMaxPath = MAX_PATH;
#else
  constexpr size_t kMaxPath = PATH_MAX;
#endif

  std::string normalized_js_lcov_file =
      NormalizePath(file, GetWorkingDirectory());
  std::string folder_path = DirName(normalized_js_lcov_file);
  std::string wasm_lcov_file =
      RemoveExtension(normalized_js_lcov_file) + "-wasm.lcov";
  if (wasm_lcov_file.length() >= kMaxPath) {
    fprintf(stderr, "Invalid wasm-lcov filename '%s', the path is too long.\n",
            wasm_lcov_file.c_str());
    return;
  }
  std::ofstream sink(wasm_lcov_file.c_str(), std::ofstream::app);

  for (size_t i_script = 0; i_script < coverage.ScriptCount(); i_script++) {
    debug::Coverage::ScriptData script_data = coverage.GetScriptData(i_script);
    Local<debug::Script> script = script_data.GetScript();
    auto wasm_script = Utils::OpenDirectHandle(*script);
    i::CppGCManaged<i::wasm::NativeModule>::Ptr native_module =
        wasm_script->wasm_native_module();
    const i::wasm::WasmModule* wasm_module = native_module->module();

    constexpr int kMaxDisasmFileNameSize = 33;
    char disasm_file_name[kMaxDisasmFileNameSize];
    snprintf(disasm_file_name, kMaxDisasmFileNameSize, "wasm-%zu.disasm",
             i_script);
    std::string disasm_file_path = folder_path + "/" + disasm_file_name;
    if (disasm_file_path.length() >= kMaxPath) {
      fprintf(stderr,
              "Invalid wasm disassembly filename '%s', the path is too long.\n",
              disasm_file_path.c_str());
      return;
    }
    std::ofstream disasm_file(disasm_file_path.c_str());

    std::vector<int> function_body_offsets;
    std::map<uint32_t, uint32_t> bytecode_disasm_offsets;
    uint32_t lines_count = native_module->DisassembleForLcov(
        disasm_file, function_body_offsets, bytecode_disasm_offsets);

    std::vector<uint32_t> lines;
    lines.resize(lines_count);

    sink << "SF:";
    sink << disasm_file_path << std::endl;

    DCHECK_EQ(script_data.FunctionCount(), wasm_module->num_defined_functions);

    for (size_t defined_function_index = 0;
         defined_function_index < wasm_module->num_defined_functions;
         defined_function_index++) {
      debug::Coverage::FunctionData function_data =
          script_data.GetFunctionData(defined_function_index);
      const i::wasm::WasmFunction& function =
          wasm_module->functions[wasm_module->num_imported_functions +
                                 defined_function_index];

      // Write function stats.
      {
        // {function_body_offsets} contains 2 * num_defined_functions entries,
        // for each not imported function it contains the bytecode offset of the
        // first instruction in the function, followed by the end offset.
        int start_line = bytecode_disasm_offsets[function.code.offset()];
        uint32_t first_instruction_offset =
            function_body_offsets[defined_function_index * 2];
        int first_instruction_line =
            bytecode_disasm_offsets[first_instruction_offset];
        uint32_t block_count = function_data.BlockCount() == 0
                                   ? 0
                                   : function_data.GetBlockData(0).Count();

        Local<String> function_name;
        std::stringstream name_stream;
        if (function_data.Name().ToLocal(&function_name)) {
          name_stream << ToSTLString(isolate, function_name);
        } else {
          name_stream << "<" << start_line << ">";
        }

        // Function header.
        WriteLcovDataForNamedRange(sink, &lines, name_stream.str(), start_line,
                                   first_instruction_line, block_count);
      }

      // Process inner blocks.
      for (size_t i_block = 0; i_block < function_data.BlockCount();
           i_block++) {
        debug::Coverage::BlockData block_data =
            function_data.GetBlockData(i_block);
        int start_offset = block_data.StartOffset() + function.code.offset();
        auto it = bytecode_disasm_offsets.upper_bound(start_offset);
        DCHECK_NE(it, bytecode_disasm_offsets.begin());
        int start_line = (--it)->second;
        int end_offset = block_data.EndOffset() + function.code.offset();
        it = bytecode_disasm_offsets.upper_bound(end_offset);
        DCHECK_NE(it, bytecode_disasm_offsets.begin());
        int end_line = (--it)->second;
        WriteLcovDataForRange(&lines, start_line, end_line, block_data.Count());
      }
    }
    // Write per-line coverage. LCOV uses 1-based line numbers.
    for (size_t j = 0; j < lines.size(); j++) {
      sink << "DA:" << (j + 1) << "," << lines[j] << std::endl;
    }
    sink << "end_of_record" << std::endl;
  }
  printf("Wrote WebAssembly LCOV data to %s\n", wasm_lcov_file.c_str());
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Write coverage data in LCOV format. See man page for geninfo(1).
void Shell::WriteLcovData(v8::Isolate* isolate, const char* file) {
  if (!file) return;

#if V8_ENABLE_WEBASSEMBLY
  if (i::v8_flags.wasm_code_coverage) {
    WriteWasmLcovData(isolate, file);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  HandleScope handle_scope(isolate);
  debug::Coverage coverage = debug::Coverage::CollectPrecise(isolate);
  std::ofstream sink(file, std::ofstream::app);
  for (size_t i = 0; i < coverage.ScriptCount(); i++) {
    debug::Coverage::ScriptData script_data = coverage.GetScriptData(i);
    Local<debug::Script> script = script_data.GetScript();
    // Skip unnamed scripts.
    Local<String> name;
    if (!script->Name().ToLocal(&name)) continue;
    std::string file_name = ToSTLString(isolate, name);
    // Skip scripts not backed by a file.
    if (!std::ifstream(file_name).good()) continue;
    sink << "SF:";
    sink << NormalizePath(file_name, GetWorkingDirectory()) << std::endl;
    std::vector<uint32_t> lines;
    for (size_t j = 0; j < script_data.FunctionCount(); j++) {
      debug::Coverage::FunctionData function_data =
          script_data.GetFunctionData(j);

      // Write function stats.
      {
        debug::Location start =
            script->GetSourceLocation(function_data.StartOffset());
        debug::Location end =
            script->GetSourceLocation(function_data.EndOffset());
        int start_line = start.GetLineNumber();
        int end_line = end.GetLineNumber();
        uint32_t count = function_data.Count();

        Local<String> function_name;
        std::stringstream name_stream;
        if (function_data.Name().ToLocal(&function_name)) {
          name_stream << ToSTLString(isolate, function_name);
        } else {
          name_stream << "<" << start_line + 1 << "-";
          name_stream << start.GetColumnNumber() << ">";
        }

        WriteLcovDataForNamedRange(sink, &lines, name_stream.str(), start_line,
                                   end_line, count);
      }

      // Process inner blocks.
      for (size_t k = 0; k < function_data.BlockCount(); k++) {
        debug::Coverage::BlockData block_data = function_data.GetBlockData(k);
        int start_line = LineFromOffset(script, block_data.StartOffset());
        int end_line = LineFromOffset(script, block_data.EndOffset() - 1);
        uint32_t count = block_data.Count();
        WriteLcovDataForRange(&lines, start_line, end_line, count);
      }
    }
    // Write per-line coverage. LCOV uses 1-based line numbers.
    for (size_t j = 0; j < lines.size(); j++) {
      sink << "DA:" << (j + 1) << "," << lines[j] << std::endl;
    }
    sink << "end_of_record" << std::endl;
  }
}

void Shell::OnExit(v8::Isolate* isolate, bool dispose) {
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  // Also reset watchpoints here to cover early exits via `quit()`. This is a
  // no-op on non-main threads (e.g. Worker or `--isolate` threads).
  if (v8::Shell::options.memory_corruption_via_watchpoints) {
    ResetAllHardwareWatchpoints();
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  if (UseMockDOM()) mock_dom::Shutdown(isolate);
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
  platform::NotifyIsolateShutdown(g_default_platform, isolate);

  if (Worker* worker = Worker::GetCurrentWorker()) {
    // When invoking `quit` on a worker isolate, the worker needs to reach
    // State::kTerminated before invoking Isolate::Dispose. This is because the
    // main thread tries to terminate all workers at the end, which can happen
    // concurrently to Isolate::Dispose.
    worker->EnterTerminatedState();
  }

  if (dispose) {
    isolate->Dispose();
  } else {
    // Normally, Dispose() prints counters. Benchmarks expect counters to be
    // printed on process exit, so do so manually if not disposing.
    isolate->DumpAndResetStats();
  }

  // Simulate errors before disposing V8, as that resets flags (via
  // FlagList::ResetAllFlags()), but error simulation reads the random seed.
  if (options.simulate_errors && is_valid_fuzz_script()) {
    // Simulate several errors detectable by fuzzers behind a flag if the
    // minimum file size for fuzzing was executed.
    FuzzerMonitor::SimulateErrors();
  }

  if (dispose) {
    V8::Dispose();
    V8::DisposePlatform();
  }

  if (options.dump_counters || options.dump_counters_nvp) {
    DumpCounters();
  }

  if (options.dump_system_memory_stats) {
    int peak_memory_usage = base::OS::GetPeakMemoryUsageKb();
    std::cout << "System peak memory usage (kb): " << peak_memory_usage
              << std::endl;
    // TODO(jdapena): call rusage platform independent call, and extract peak
    // memory usage to print it
  }

  // Only delete the counters if we are done executing; after calling `quit`,
  // other isolates might still be running and accessing that memory. This is a
  // memory leak, which is OK in this case.
  if (dispose) {
    delete counters_file_;
    delete counter_map_;
  }
}

void Shell::DumpCounters() {
  base::MutexGuard mutex_guard(&counter_mutex_);
  std::vector<std::pair<std::string, Counter*>> counters(counter_map_->begin(),
                                                         counter_map_->end());
  std::sort(counters.begin(), counters.end());

  if (options.dump_counters_nvp) {
    // Dump counters as name-value pairs.
    for (const auto& pair : counters) {
      std::string key = pair.first;
      Counter* counter = pair.second;
      if (counter->is_histogram()) {
        std::cout << "\"c:" << key << "\"=" << counter->count() << "\n";
        std::cout << "\"t:" << key << "\"=" << counter->sample_total() << "\n";
      } else {
        std::cout << "\"" << key << "\"=" << counter->count() << "\n";
      }
    }
    return;
  }

  // Dump counters in formatted boxes.
  constexpr int kNameBoxSize = 64;
  constexpr int kValueBoxSize = 13;
  std::cout << std::string(kNameBoxSize, '-') << "+"
            << std::string(kValueBoxSize - 1, '-') << "\n";
  std::cout << "Name" << std::string(kNameBoxSize - 4, ' ') << "| Value"
            << std::string(kValueBoxSize - 7, ' ') << "\n";
  std::cout << std::string(kNameBoxSize, '-') << "+"
            << std::string(kValueBoxSize - 1, '-') << "\n";
  for (const auto& pair : counters) {
    std::string key = pair.first;
    Counter* counter = pair.second;
    if (counter->is_histogram()) {
      std::cout << "c:" << std::setw(kNameBoxSize - 2) << std::left << key
                << std::setw(kValueBoxSize) << std::right << counter->count()
                << "\n";
      std::cout << "t:" << std::setw(kNameBoxSize - 2) << std::left << key
                << std::setw(kValueBoxSize) << std::right
                << counter->sample_total() << "\n";
    } else {
      std::cout << std::setw(kNameBoxSize) << std::left << key
                << std::setw(kValueBoxSize) << std::right << counter->count()
                << "\n";
    }
  }
}

void Dummy(char* arg) {}

V8_NOINLINE void FuzzerMonitor::SimulateErrors() {
  // Initialize a fresh RNG to not interfere with JS execution.
  std::unique_ptr<base::RandomNumberGenerator> rng;
  int64_t seed = i::v8_flags.random_seed;
  if (seed != 0) {
    rng = std::make_unique<base::RandomNumberGenerator>(seed);
  } else {
    rng = std::make_unique<base::RandomNumberGenerator>();
  }

  double p = rng->NextDouble();
  if (p < 0.1) {
    ControlFlowViolation();
  } else if (p < 0.2) {
    DCheck();
  } else if (p < 0.3) {
    Fatal();
  } else if (p < 0.4) {
    ObservableDifference();
  } else if (p < 0.5) {
    UndefinedBehavior();
  } else if (p < 0.6) {
    UseAfterFree();
  } else if (p < 0.7) {
    UseOfUninitializedValue();
  }
}

V8_NOINLINE void FuzzerMonitor::ControlFlowViolation() {
  // Control flow violation caught by CFI.
  void (*func)() = (void (*)())&Dummy;
  func();
}

V8_NOINLINE void FuzzerMonitor::DCheck() {
  // Caught in debug builds.
  constexpr bool kSimulatedDcheckError = false;
  USE(kSimulatedDcheckError);
  DCHECK(kSimulatedDcheckError);
}

V8_NOINLINE void FuzzerMonitor::Fatal() {
  // Caught in all build types.
  FATAL("Fake error.");
}

V8_NOINLINE void FuzzerMonitor::ObservableDifference() {
  // Observable difference caught by differential fuzzing.
  printf("___fake_difference___\n");
}

V8_NOINLINE void FuzzerMonitor::UndefinedBehavior() {
  // Caught by UBSAN.
  int32_t val = -1;
  USE(val << val);
}

V8_NOINLINE void FuzzerMonitor::UseAfterFree() {
  // Use-after-free caught by ASAN.
#if defined(__clang__)  // GCC-12 detects this at compile time!
  START_IGNORE_LIFETIME_SAFETY_WARNINGS();
  std::vector<bool>* storage = new std::vector<bool>(3);
  delete storage;
  USE(storage->at(1));
  END_IGNORE_LIFETIME_SAFETY_WARNINGS();
#endif
}

V8_NOINLINE void FuzzerMonitor::UseOfUninitializedValue() {
// Use-of-uninitialized-value caught by MSAN.
#if defined(__clang__)
  int uninitialized[1];
  if (uninitialized[0]) USE(uninitialized);
#endif
}

namespace {

std::optional<std::string> ReadFileFromDisk(
    const char* name, std::optional<size_t> max_size = std::nullopt) {
  FILE* file = base::OS::FOpen(name, "rb");
  if (file == nullptr) return std::nullopt;

  constexpr size_t kDefaultChunkSize = 4 * i::KB;
  constexpr size_t kMaxChunkSize = 1 * i::MB;
  size_t next_chunk_size = kDefaultChunkSize;

  if (fseek(file, 0, SEEK_END) == 0) {
    long size_hint = ftell(file);  // NOLINT(runtime/int)
    rewind(file);
    if (size_hint > 0) {
      size_t unsigned_hint = static_cast<size_t>(size_hint);
      if (max_size && unsigned_hint > *max_size) {
        base::Fclose(file);
        FATAL("Input file too large (%zu bytes)", unsigned_hint);
      }
      // Read `unsigned_hint + 1` in one go, so unmodified regular files need
      // a single allocation and hit EOF in a single fread().
      next_chunk_size = unsigned_hint + 1;
    }
  } else {
    clearerr(file);
  }

  std::string result;
  while (true) {
    size_t offset = result.size();
    if (max_size) {
      next_chunk_size = std::min(next_chunk_size, *max_size - offset + 1);
    }
    result.resize(offset + next_chunk_size);
    size_t bytes_read = fread(result.data() + offset, 1, next_chunk_size, file);
    result.resize(offset + bytes_read);
    if (max_size && result.size() > *max_size) {
      base::Fclose(file);
      FATAL("Input file too large (> %zu bytes)", *max_size);
    }
    if (bytes_read < next_chunk_size) {
      if (ferror(file)) {
        base::Fclose(file);
        return std::nullopt;
      }
      break;
    }
    next_chunk_size = kMaxChunkSize;
  }
  base::Fclose(file);
  return result;
}

// Fast path for readbuffer(): reads a file of known size directly into a new
// uninitialized ArrayBuffer, avoiding intermediate buffers and copies. Returns
// an empty handle if the size is not known up front (e.g. /proc files) or does
// not match the file contents (concurrent resize); callers then fall back to
// the chunked reader.
MaybeLocal<v8::ArrayBuffer> TryReadFileIntoArrayBuffer(Isolate* isolate,
                                                       const char* name) {
  FILE* file = base::OS::FOpen(name, "rb");
  if (file == nullptr) return {};
  long size_hint =  // NOLINT(runtime/int)
      fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
  rewind(file);
  MaybeLocal<v8::ArrayBuffer> result;
  if (size_hint > 0) {
    size_t size = static_cast<size_t>(size_hint);
    Local<v8::ArrayBuffer> buffer = v8::ArrayBuffer::New(
        isolate, size, BackingStoreInitializationMode::kUninitialized);
    // The fgetc() detects files that grew since the size was determined.
    if (fread(buffer->Data(), 1, size, file) == size && fgetc(file) == EOF &&
        !ferror(file)) {
      result = buffer;
    }
  }
  base::Fclose(file);
  return result;
}

}  // namespace

std::optional<base::UniqueArray<char>> Shell::ReadChars(const char* name) {
  if (options.read_from_tcp_port >= 0) {
    return ReadCharsFromTcpPort(name);
  }
  std::optional<std::string> content = ReadFileFromDisk(name);
  if (!content) return std::nullopt;
  auto chars = base::UniqueArray<char>::NewForOverwrite(content->size());
  if (!content->empty()) {
    base::MemCopy(chars.data(), content->data(), content->size());
  }
  return chars;
}

MaybeLocal<PrimitiveArray> Shell::ReadLines(Isolate* isolate,
                                            const char* name) {
  std::optional<base::UniqueArray<char>> data = ReadChars(name);

  if (!data) {
    return MaybeLocal<PrimitiveArray>();
  }
  // TODO(C++23): Replace with std::ispanstream once Clang supports it.
  std::stringstream stream(std::string(data->data(), data->size()));
  std::string line;
  std::vector<std::string> lines;
  while (std::getline(stream, line, '\n')) {
    lines.emplace_back(line);
  }
  // Create a Local<PrimitiveArray> off the read lines.
  int size = base::checked_cast<int>(lines.size());
  Local<PrimitiveArray> exports = PrimitiveArray::New(isolate, size);
  for (int i = 0; i < size; ++i) {
    MaybeLocal<String> maybe_str = v8::String::NewFromUtf8(
        isolate, lines[i].c_str(), NewStringType::kNormal,
        static_cast<int>(lines[i].length()));
    Local<String> str;
    if (!maybe_str.ToLocal(&str)) {
      return MaybeLocal<PrimitiveArray>();
    }
    exports->Set(isolate, i, str);
  }
  return exports;
}

void Shell::ReadBuffer(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  static_assert(sizeof(char) == sizeof(uint8_t),
                "char and uint8_t should both have 1 byte");
  Isolate* isolate = info.GetIsolate();
  SafeUtf8Value filename(isolate, info[0]);
  if (!filename) return;

  if (Local<v8::ArrayBuffer> buffer;
      options.read_from_tcp_port < 0 &&
      TryReadFileIntoArrayBuffer(isolate, *filename).ToLocal(&buffer)) {
    info.GetReturnValue().Set(buffer);
    return;
  }

  std::optional<base::UniqueArray<char>> data = ReadChars(*filename);
  if (!data) {
    std::ostringstream error_msg;
    error_msg << "Error reading file \""
              << std::string_view{*filename,
                                  std::min(size_t{50}, filename.length())}
              << (filename.length() > 50 ? "[...]" : "") << "\"";
    ThrowError(isolate, error_msg.str());
    return;
  }
  Local<v8::ArrayBuffer> buffer = ArrayBuffer::New(isolate, data->size());
  base::MemCopy(buffer->GetBackingStore()->Data(), data->data(), data->size());

  info.GetReturnValue().Set(buffer);
}

void Shell::ReadLine(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Local<v8::String> input;
  if (!ReadFromStdin(info.GetIsolate()).ToLocal(&input)) {
    // In case of an error or EOF, the empty handle will set the default return
    // value.
    CHECK(input.IsEmpty());
  }
  info.GetReturnValue().Set(input);
}

// Reads a file into a memory blob.
std::optional<std::string> Shell::ReadFileData(Isolate* isolate,
                                               const char* name,
                                               bool should_throw,
                                               std::optional<size_t> max_size) {
  std::optional<std::string> data = ReadFileFromDisk(name, max_size);
  if (!data) {
    if (should_throw) {
      std::ostringstream oss;
      oss << "Error loading file: " << TruncateForError(name);
      ThrowError(isolate, oss.view());
    }
    return std::nullopt;
  }
  return data;
}

// Reads a file into a v8 string.
MaybeLocal<String> Shell::ReadFile(Isolate* isolate, const char* name,
                                   bool should_throw) {
  std::optional<std::string> file =
      ReadFileData(isolate, name, should_throw, size_t{String::kMaxLength});
  if (!file) {
    return MaybeLocal<String>();
  }
  static_assert(String::kMaxLength <= i::kMaxInt);
  return CreateStringFromExternalData(isolate, *file);
}

// Reads a file into a std::string.
std::optional<std::string> Shell::ReadFileToString(const char* name) {
  return ReadFileFromDisk(name);
}

void Shell::WriteChars(const char* name, uint8_t* buffer, size_t buffer_size) {
  FILE* file = base::Fopen(name, "w");
  if (file == nullptr) return;
  fwrite(buffer, 1, buffer_size, file);
  base::Fclose(file);
}

void Shell::RunShell(Isolate* isolate) {
  Global<Context> context;
  {
    HandleScope scope(isolate);
    Local<Context> local_context =
        Local<Context>::New(isolate, evaluation_context_);
    if (local_context.IsEmpty()) {
      if (!CreateEvaluationContext(isolate).ToLocal(&local_context)) {
        DCHECK(isolate->IsExecutionTerminating());
        return;
      }
      evaluation_context_.Reset(isolate, local_context);
      stringify_function_.Reset();
    }
    context.Reset(isolate, local_context);
  }
  PerIsolateData::RealmScope realm_scope(isolate, context);
  printf("V8 version %s\n", V8::GetVersion());
  while (true) {
    Global<Value> global_result;
    bool success;
    {
      HandleScope scope(isolate);
      Context::Scope context_scope(context.Get(isolate));
      printf("d8> ");
      Local<String> input;
      if (!Shell::ReadFromStdin(isolate).ToLocal(&input)) break;
      Local<String> name = String::NewFromUtf8Literal(isolate, "(d8)");
      success = ExecuteSource(isolate, Source::FromString(input), name,
                              kReportExceptions, &global_result);
      CHECK_EQ(success, !global_result.IsEmpty());
    }
    if (!FinishExecuting(isolate, context)) success = false;
    if (IsExecutionTerminatingOrRequested(isolate)) break;
    if (success) {
      HandleScope scope(isolate);
      Context::Scope context_scope(context.Get(isolate));
      Local<Value> result = global_result.Get(isolate);
      if (options.test_shell) {
        if (!result->IsUndefined()) {
          // If all went well and the result wasn't undefined then print
          // the returned value.
          v8::String::Utf8Value str(isolate, result);
          fwrite(*str, sizeof(**str), str.length(), stdout);
          printf("\n");
        }
      } else {
        v8::String::Utf8Value str(isolate, Stringify(isolate, result));
        fwrite(*str, sizeof(**str), str.length(), stdout);
        printf("\n");
      }
    }
  }
  printf("\n");
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  // Reset any watchpoints armed during the interactive shell session before
  // post-shell teardown (e.g. `cpu_profiler->StopProfiling` and the final
  // shutdown `CollectGarbage`).
  if (options.memory_corruption_via_watchpoints) {
    ResetAllHardwareWatchpoints();
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
}



SourceGroup::~SourceGroup() {
  delete thread_;
  thread_ = nullptr;
}

bool ends_with(const char* input, const char* suffix) {
  size_t input_length = strlen(input);
  size_t suffix_length = strlen(suffix);
  if (suffix_length <= input_length) {
    return strcmp(input + input_length - suffix_length, suffix) == 0;
  }
  return false;
}

bool AddBundleModule(Isolate* isolate, const std::string& name,
                     const std::string& content) {
  {
    i::ParkedMutexGuard lock_guard(
        reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate(),
        bundle_module_files_mutex.Pointer());
    if (bundle_module_files.emplace(name, content).second) return true;
  }
  std::cout << "Error: Duplicate bundle module: " << name << "\n";
  return false;
}

constexpr char kBundleMarkerPrefix[] = "// JS_BUNDLE_";
constexpr char kBundleScriptMarker[] = "// JS_BUNDLE_SCRIPT";

// One part of a bundle: the marker line (without the line break) and the
// content up to the next marker.
struct BundlePart {
  std::string header;
  std::string content;
};

// Splits a bundle into its parts. Returns false if the content is not a bundle.
bool SplitBundle(const std::string& content, std::vector<BundlePart>* parts) {
  // Find the first // JS_BUNDLE_ comment. It's either
  // "// JS_BUNDLE_SCRIPT", "// JS_BUNDLE_MODULE:filename.mjs", or "//
  // JS_BUNDLE_MODULE_ENTRYPOINT". Then find either the end of the file, or the
  // next // JS_BUNDLE_ comment. Between those locations, we have our file (or
  // module).
  std::string marker_prefix = kBundleMarkerPrefix;

  size_t pos = 0;
  // Skip whitespace and comments before the first marker.
  while (pos < content.length()) {
    if (isspace(content[pos])) {
      pos++;
      continue;
    }
    if (pos + 2 <= content.length() && content[pos] == '/') {
      if (content[pos + 1] == '/') {
        // Check if it's a marker.
        if (content.compare(pos, marker_prefix.length(), marker_prefix) == 0) {
          break;
        }
        // Skip single line comment.
        pos = content.find('\n', pos);
        if (pos == std::string::npos) return false;
        pos++;
        continue;
      } else if (content[pos + 1] == '*') {
        // Skip multi-line comment.
        pos = content.find("*/", pos + 2);
        if (pos == std::string::npos) return false;
        pos += 2;
        continue;
      }
    }
    // Not a bundle if we encounter anything else.
    return false;
  }

  if (pos >= content.length()) return false;

  while (pos < content.length()) {
    // We expect a marker at pos.
    if (content.compare(pos, marker_prefix.length(), marker_prefix) != 0) {
      break;
    }

    size_t nl_pos = content.find('\n', pos);
    std::string header;
    if (nl_pos == std::string::npos) {
      header = content.substr(pos);
      pos = content.length();
    } else {
      header = content.substr(pos, nl_pos - pos);
      if (!header.empty() && header.back() == '\r') header.pop_back();
      pos = nl_pos + 1;
    }

    // Find the next marker.
    size_t next_marker = content.find(marker_prefix, pos);
    size_t part_end =
        (next_marker == std::string::npos) ? content.length() : next_marker;

    parts->push_back({std::move(header), content.substr(pos, part_end - pos)});
    pos = part_end;
  }
  return true;
}

bool TryExecuteBundle(Isolate* isolate, const std::string& content,
                      Local<String> file_name, bool* out_success) {
  // We first gather all scripts and modules, and then execute the scripts and
  // the module entrypoints in order.
  std::vector<BundlePart> parts;
  if (!SplitBundle(content, &parts)) return false;

  std::string script_marker = kBundleScriptMarker;
  std::string module_marker_prefix = "// JS_BUNDLE_MODULE:";
  std::string entrypoint_marker_prefix = "// JS_BUNDLE_MODULE_ENTRYPOINT";

  struct ExecutionItem {
    enum Type { kScript, kModuleEntrypoint };
    Type type;
    std::string content_or_name;
  };
  std::vector<ExecutionItem> execution_order;

  for (const BundlePart& part : parts) {
    const std::string& header = part.header;
    const std::string& part_content = part.content;

    if (header == script_marker) {
      execution_order.push_back({ExecutionItem::kScript, part_content});
    } else if (header.starts_with(module_marker_prefix)) {
      std::string m_name = header.substr(module_marker_prefix.length());
      std::string normalized_name =
          NormalizeModuleSpecifier(m_name, GetWorkingDirectory());
      if (!AddBundleModule(isolate, normalized_name, part_content)) {
        *out_success = false;
        return true;
      }
    } else if (header.starts_with(entrypoint_marker_prefix)) {
      std::string m_name;
      if (header.length() > entrypoint_marker_prefix.length() &&
          header[entrypoint_marker_prefix.length()] == ':') {
        m_name = header.substr(entrypoint_marker_prefix.length() + 1);
      } else {
        m_name = "entrypoint_" + std::to_string(bundle_anon_module_counter++) +
                 ".mjs";
      }
      std::string normalized_name =
          NormalizeModuleSpecifier(m_name, GetWorkingDirectory());
      if (!AddBundleModule(isolate, normalized_name, part_content)) {
        *out_success = false;
        return true;
      }
      execution_order.push_back(
          {ExecutionItem::kModuleEntrypoint, normalized_name});
    } else {
      std::cout << "Warning: Unknown bundle marker: " << header << "\n";
    }
  }

  // Second pass: Execution
  for (const auto& item : execution_order) {
    Shell::set_script_executed();
    if (item.type == ExecutionItem::kScript) {
      Local<String> source =
          String::NewFromUtf8(isolate, item.content_or_name.c_str())
              .ToLocalChecked();
      if (!Shell::ExecuteSource(isolate, Shell::Source::FromString(source),
                                file_name, Shell::kReportExceptions)) {
        *out_success = false;
      }
    } else if (item.type == ExecutionItem::kModuleEntrypoint) {
      if (!Shell::ExecuteModule(isolate, item.content_or_name.c_str())) {
        *out_success = false;
      }
    }
  }

  return true;  // Bundle handled successfully (even if execution failed)
}

bool SourceGroup::ReadBundleReprlScripts(std::vector<std::string>* scripts) {
  const char* file_name = nullptr;
  for (int i = begin_offset_; i < end_offset_; ++i) {
    const char* arg = argv_[i];
    if (arg == nullptr) continue;
    if (strcmp(arg, "-e") == 0 || strcmp(arg, "--module") == 0 ||
        strcmp(arg, "--json") == 0) {
      printf("Error: --bundle-reprl does not support %s\n", arg);
      return false;
    }
    // Ignore other options. They have been parsed already.
    if (arg[0] == '-') continue;
    if (file_name != nullptr) {
      printf("Error: --bundle-reprl needs exactly one bundle file\n");
      return false;
    }
    file_name = arg;
  }
  if (file_name == nullptr) {
    printf("Error: --bundle-reprl needs exactly one bundle file\n");
    return false;
  }
  std::optional<std::string> content = Shell::ReadFileToString(file_name);
  if (!content) {
    printf("Error reading '%s'\n", file_name);
    return false;
  }
  std::vector<BundlePart> parts;
  if (!SplitBundle(*content, &parts)) {
    printf("Error: '%s' is not a bundle\n", file_name);
    return false;
  }
  for (BundlePart& part : parts) {
    if (part.header != kBundleScriptMarker) {
      printf("Error: --bundle-reprl supports only %s parts, not: %s\n",
             kBundleScriptMarker, part.header.c_str());
      return false;
    }
    scripts->push_back(std::move(part.content));
  }
  return true;
}

bool SourceGroup::Execute(Isolate* isolate) {
  bool success = true;
#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
  if (fuzzilli_reprl) {
    HandleScope handle_scope(isolate);
    Local<String> file_name =
        String::NewFromUtf8(isolate, "fuzzcode.js", NewStringType::kNormal)
            .ToLocalChecked();

    size_t script_size;
    CHECK_EQ(read(REPRL_CRFD, &script_size, 8), 8);
    char* buffer = new char[script_size + 1];
    char* ptr = buffer;
    size_t remaining = script_size;
    while (remaining > 0) {
      ssize_t rv = read(REPRL_DRFD, ptr, remaining);
      CHECK_GE(rv, 0);
      remaining -= rv;
      ptr += rv;
    }
    buffer[script_size] = 0;

    std::string content(buffer, script_size);
    delete[] buffer;

    bool handled_as_bundle = false;
    if (Shell::options.bundle) {
      handled_as_bundle =
          TryExecuteBundle(isolate, content, file_name, &success);
    }

    if (!handled_as_bundle) {
      Local<String> source =
          String::NewFromUtf8(isolate, content.c_str(), NewStringType::kNormal)
              .ToLocalChecked();
      Shell::set_script_executed();
      if (!Shell::ExecuteSource(isolate, Shell::Source::FromString(source),
                                file_name, Shell::kReportExceptions)) {
        Shell::fuzzilli_reprl_failed_ = true;
        return true;
      }
    } else if (!success) {
      Shell::fuzzilli_reprl_failed_ = true;
      return true;  // Bundle execution failed
    }
  }
#endif  // defined(V8_FUZZILLI) || defined(V8_REDLINE)
  for (int i = begin_offset_; i < end_offset_; ++i) {
    const char* arg = argv_[i];
    if (arg == nullptr) continue;
    // When we hit -C, switch to the new CWD and stay there
    if (i == Shell::options.post_filtering_cwd_index) {
      Shell::ChangeWorkingDirectory(Shell::options.cwd);
      continue;
    }

    if (strcmp(arg, "-e") == 0 && i + 1 < end_offset_) {
      // Execute argument given to -e option directly.
      HandleScope handle_scope(isolate);
      Local<String> file_name = String::NewFromUtf8Literal(isolate, "unnamed");
      Local<String> source =
          String::NewFromUtf8(isolate, argv_[i + 1]).ToLocalChecked();
      Shell::set_script_executed();
      if (!Shell::ExecuteSource(isolate, Shell::Source::FromString(source),
                                file_name, Shell::kReportExceptions)) {
        success = false;
        break;
      }
      ++i;
      continue;
    } else if (ends_with(arg, ".mjs")) {
      Shell::set_script_executed();
      if (!Shell::ExecuteModule(isolate, arg)) {
        success = false;
        break;
      }
      continue;
    } else if (strcmp(arg, "--module") == 0 && i + 1 < end_offset_) {
      // Treat the next file as a module.
      arg = argv_[++i];
      Shell::set_script_executed();
      if (!Shell::ExecuteModule(isolate, arg)) {
        success = false;
        break;
      }
      continue;
    } else if (strcmp(arg, "--json") == 0 && i + 1 < end_offset_) {
      // Treat the next file as a JSON file.
      arg = argv_[++i];
      Shell::set_script_executed();
      if (!Shell::LoadJSON(isolate, arg)) {
        success = false;
        break;
      }
      continue;
    } else if (arg[0] == '-') {
      // Ignore other options. They have been parsed already.
      continue;
    }

    // Use all other arguments as names of files to load and run.
    HandleScope handle_scope(isolate);
    Local<String> file_name =
        String::NewFromUtf8(isolate, arg).ToLocalChecked();

    if (Shell::options.bundle) {
      Local<String> source;
      if (!Shell::ReadFile(isolate, arg).ToLocal(&source)) {
        printf("Error reading '%s'\n", arg);
        base::OS::ExitProcess(1);
      }
      Shell::set_script_executed();
      Shell::update_script_size(source->Length());

      bool handled_as_bundle = false;
      String::Utf8Value utf8(isolate, source);
      std::string content(*utf8, utf8.length());
      if (TryExecuteBundle(isolate, content, file_name, &success)) {
        handled_as_bundle = true;
        if (!success) break;
      }
      if (!handled_as_bundle &&
          !Shell::ExecuteSource(isolate, Shell::Source::FromString(source),
                                file_name, Shell::kReportExceptions)) {
        success = false;
        break;
      }
    } else {
      Shell::set_script_executed();
      if (!Shell::ExecuteSource(isolate, Shell::Source::FromFile(arg),
                                file_name, Shell::kReportExceptions)) {
        success = false;
        break;
      }
    }
  }
  return success;
}

SourceGroup::IsolateThread::IsolateThread(SourceGroup* group)
    : base::Thread(GetThreadOptions("IsolateThread")), group_(group) {}

void SourceGroup::ExecuteInThread() {
  Isolate::CreateParams create_params = GetDefaultIsolateCreateParams();
  Isolate* isolate = Isolate::New(create_params);

  {
    Isolate::Scope isolate_scope(isolate);
    D8Console* console = cppgc::MakeGarbageCollected<D8Console>(
        isolate->GetCppHeap()->GetAllocationHandle(), isolate);
    Shell::Initialize(isolate, console, false);
    PerIsolateData data(isolate);

    for (int i = 0; i < Shell::options.stress_runs; ++i) {
      next_semaphore_.ParkedWait(
          reinterpret_cast<i::Isolate*>(isolate)->main_thread_local_isolate());
      if (terminate_) break;
      {
        Global<Context> global_context;
        HandleScope scope(isolate);
        {
          Local<Context> context;
          if (!Shell::CreateEvaluationContext(isolate).ToLocal(&context)) {
            DCHECK(isolate->IsExecutionTerminating());
            break;
          }
          global_context.Reset(isolate, context);
        }
        PerIsolateData::RealmScope realm_scope(isolate, global_context);
        {
          // We cannot use a Context::Scope here, as it keeps a local handle to
          // the context and SourceGroup::Execute may execute a non-nestable
          // task, e.g. a stackless GC.
          global_context.Get(isolate)->Enter();
          Execute(isolate);
          global_context.Get(isolate)->Exit();
        }
        Shell::FinishExecuting(isolate, global_context);
      }
      Shell::CollectGarbage(isolate);
      done_semaphore_.Signal();
    }

    Shell::ResetOnProfileEndListener(isolate);
  }

  platform::NotifyIsolateShutdown(g_default_platform, isolate);
  isolate->Dispose();
}

void SourceGroup::StartExecuteInThread() {
  if (thread_ == nullptr) {
    thread_ = new IsolateThread(this);
    CHECK(thread_->Start());
  }
  next_semaphore_.Signal();
}

void SourceGroup::WaitForThread(const i::ParkedScope& parked) {
  if (thread_ == nullptr) return;
  done_semaphore_.ParkedWait(parked);
}

void SourceGroup::JoinThread(const i::ParkedScope& parked) {
  USE(parked);
  if (thread_ == nullptr) return;
  terminate_ = true;
  next_semaphore_.Signal();
  thread_->Join();
  delete thread_;
  thread_ = nullptr;
}

void SerializationDataQueue::Enqueue(std::unique_ptr<SerializationData> data) {
  base::MutexGuard lock_guard(&mutex_);
  data_.push_back(std::move(data));
}

bool SerializationDataQueue::Dequeue(
    std::unique_ptr<SerializationData>* out_data) {
  out_data->reset();
  base::MutexGuard lock_guard(&mutex_);
  if (data_.empty()) return false;
  *out_data = std::move(data_[0]);
  data_.erase(data_.begin());
  return true;
}

bool SerializationDataQueue::IsEmpty() {
  base::MutexGuard lock_guard(&mutex_);
  return data_.empty();
}

void SerializationDataQueue::Clear() {
  base::MutexGuard lock_guard(&mutex_);
  data_.clear();
}

Worker::Worker(Isolate* parent_isolate, const char* script)
    : script_(i::StrDup(script)),
      parent_isolate_(parent_isolate),
      parent_task_runner_(g_platform->GetForegroundTaskRunner(parent_isolate)) {
  state_.store(State::kReady);
}

Worker::~Worker() {
  CHECK(state_.load() == State::kTerminated);
  DCHECK_NULL(isolate_);
  delete thread_;
  thread_ = nullptr;
  delete[] script_;
  script_ = nullptr;
}

bool Worker::is_running() const { return state_.load() == State::kRunning; }

bool Worker::StartWorkerThread(Isolate* requester,
                               std::shared_ptr<Worker> worker,
                               base::Thread::Priority priority) {
  auto expected = State::kReady;
  CHECK(
      worker->state_.compare_exchange_strong(expected, State::kPrepareRunning));
  auto thread = new WorkerThread(worker, priority);
  worker->thread_ = thread;
  if (!thread->Start()) {
    // If starting the thread fails, we must clean up the thread object and
    // clear worker->thread_. Otherwise, the strong reference cycle (Worker <->
    // WorkerThread) prevents the Worker shared_ptr from being freed, leaking
    // script_ and the Worker instance.
    // If starting succeeds, this cycle is resolved in WorkerThread::Run().
    worker->thread_ = nullptr;
    worker->state_.store(State::kTerminated);
    delete thread;
    return false;
  }
  // Wait until the worker is ready to receive messages.
  worker->started_semaphore_.ParkedWait(
      reinterpret_cast<i::Isolate*>(requester)->main_thread_local_isolate());
  Shell::AddRunningWorker(std::move(worker));
  return true;
}

void Worker::WorkerThread::Run() {
  // Prevent a lifetime cycle from Worker -> WorkerThread -> Worker.
  // We must clear the worker_ field of the thread, but we keep the
  // worker alive via a stack root until the thread finishes execution
  // and removes itself from the running set. Thereafter the only
  // remaining reference can be from a JavaScript object via a Managed.
  auto worker = std::move(worker_);
  worker_ = nullptr;
  worker->ExecuteInThread();
  // Hand over our reference, so that it is dropped while holding the
  // workers_mutex_ (see Shell::RemoveRunningWorker). The Worker (and
  // therefore this WorkerThread) may be deleted by this call, so `this` must
  // not be accessed afterwards.
  Shell::RemoveRunningWorker(std::move(worker));
}

class ProcessMessageTask : public i::CancelableTask {
 public:
  ProcessMessageTask(i::CancelableTaskManager* task_manager,
                     std::shared_ptr<Worker> worker,
                     std::unique_ptr<SerializationData> data)
      : i::CancelableTask(task_manager),
        worker_(worker),
        data_(std::move(data)) {}

  void RunInternal() override { worker_->ProcessMessage(std::move(data_)); }

 private:
  std::shared_ptr<Worker> worker_;
  std::unique_ptr<SerializationData> data_;
};

void Worker::PostMessage(std::unique_ptr<SerializationData> data) {
  base::MutexGuard lock_guard(&worker_mutex_);
  if (!is_running()) return;
  std::unique_ptr<v8::Task> task(new ProcessMessageTask(
      task_manager_, shared_from_this(), std::move(data)));
  task_runner_->PostNonNestableTask(std::move(task));
}

class TerminateTask : public i::CancelableTask {
 public:
  TerminateTask(i::CancelableTaskManager* task_manager,
                std::shared_ptr<Worker> worker)
      : i::CancelableTask(task_manager), worker_(worker) {}

  void RunInternal() override {
    auto expected = Worker::State::kTerminating;
    CHECK(worker_->state_.compare_exchange_strong(expected,
                                                  Worker::State::kTerminated));
  }

 private:
  std::shared_ptr<Worker> worker_;
};

std::unique_ptr<SerializationData> Worker::GetMessage(Isolate* requester) {
  std::unique_ptr<SerializationData> result;
  while (!out_queue_.Dequeue(&result)) {
    // If the worker is no longer running, and there are no messages in the
    // queue, don't expect any more messages from it.
    if (!is_running()) {
      // Do try to read one more message from the queue though, in case a
      // message was posted between the previous Dequeue and the is_running()
      // check.
      out_queue_.Dequeue(&result);
      break;
    }
    out_semaphore_.ParkedWait(
        reinterpret_cast<i::Isolate*>(requester)->main_thread_local_isolate());
  }
  return result;
}

std::unique_ptr<SerializationData> Worker::TryGetMessage() {
  std::unique_ptr<SerializationData> result;
  if (!out_queue_.Dequeue(&result)) {
    return nullptr;
  }
  return result;
}

void Worker::TerminateAndWaitForThread(const i::ParkedScope& parked) {
  USE(parked);
  Terminate();
  {
    base::MutexGuard lock_guard(&worker_mutex_);
    // Prevent double-joining.
    if (is_joined_) return;
    is_joined_ = true;
  }
  thread_->Join();
}

void Worker::Terminate() {
  base::MutexGuard lock_guard(&worker_mutex_);
  auto expected = State::kRunning;
  if (!state_.compare_exchange_strong(expected, State::kTerminating)) return;
  std::unique_ptr<v8::Task> task(
      new TerminateTask(task_manager_, shared_from_this()));
  task_runner_->PostTask(std::move(task));
  // Also schedule an interrupt in case the worker is running code and never
  // returning to the event queue. Since we checked the state before, and we are
  // holding the {worker_mutex_}, it's safe to access the isolate.
  isolate_->TerminateExecution();
}

void Worker::EnterTerminatedState() {
  base::MutexGuard lock_guard(&worker_mutex_);
  state_.store(State::kTerminated);
  CHECK(!is_running());
  task_runner_.reset();
  task_manager_ = nullptr;
}

void Worker::ProcessMessage(std::unique_ptr<SerializationData> data) {
  if (!is_running()) return;
  DCHECK_NOT_NULL(isolate_);
  HandleScope scope(isolate_);
  Local<Context> context = context_.Get(isolate_);
  Context::Scope context_scope(context);
  Local<Object> global = context->Global();

  // Get the message handler.
  MaybeLocal<Value> maybe_onmessage = global->Get(
      context, String::NewFromUtf8Literal(isolate_, "onmessage",
                                          NewStringType::kInternalized));
  Local<Value> onmessage;
  if (!maybe_onmessage.ToLocal(&onmessage) || !onmessage->IsFunction()) return;
  Local<Function> onmessage_fun = onmessage.As<Function>();

  v8::TryCatch try_catch(isolate_);
  try_catch.SetVerbose(true);
  Local<Value> value;
  if (Shell::DeserializeValue(isolate_, std::move(data)).ToLocal(&value)) {
    DCHECK(!isolate_->IsExecutionTerminating());
    Local<Object> event = Object::New(isolate_);
    event
        ->CreateDataProperty(
            context,
            String::NewFromUtf8Literal(isolate_, "data",
                                       NewStringType::kInternalized),
            value)
        .ToChecked();
    Local<Value> argv[] = {event};
    MaybeLocal<Value> result = onmessage_fun->Call(context, global, 1, argv);
    USE(result);
  }
  if (isolate_->IsExecutionTerminating()) {
    // Re-schedule an interrupt in case the worker is going to run more code
    // and never return to the event queue.
    isolate_->TerminateExecution();
  }
}

void Worker::ProcessMessages() {
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate_);
  i::SaveAndSwitchContext saved_context(i_isolate, {});
  SealHandleScope shs(isolate_);

  DCHECK(!isolate_->IsExecutionTerminating());
  TryCatch try_catch(isolate_);
  try_catch.SetVerbose(true);

  while (is_running() && v8::platform::PumpMessageLoop(
                             g_default_platform, isolate_,
                             platform::MessageLoopBehavior::kWaitForWork)) {
    if (try_catch.HasCaught() || isolate_->IsExecutionTerminating()) return;
    if (is_running()) {
      MicrotasksScope::PerformCheckpoint(isolate_);
      // A microtask can also terminate execution (e.g. by handling a
      // termination interrupt scheduled by the previous task). Do not run
      // further tasks in that case; they would enter V8 while terminating.
      if (try_catch.HasCaught() || isolate_->IsExecutionTerminating()) return;
    }
  }
}

// static
void Worker::SetCurrentWorker(Worker* worker) {
  CHECK_NULL(current_worker_);
  current_worker_ = worker;
}

namespace {
// This tag value has been picked arbitrarily between 0 and
// V8_EXTERNAL_POINTER_TAG_COUNT.
constexpr v8::ExternalPointerTypeTag kWorkerTag = 8;
}  // namespace

// static
Worker* Worker::GetCurrentWorker() { return current_worker_; }

void Worker::ExecuteInThread() {
  Isolate::CreateParams create_params = GetDefaultIsolateCreateParams();
  isolate_ = Isolate::New(create_params);

  // TODO(mdanylo): can we omit dump disable here?
#ifdef V8_DUMPLING
  v8::internal::Isolate* internal_isolate =
      reinterpret_cast<v8::internal::Isolate*>(isolate_);
  internal_isolate->dumpling_manager()->SetIsolateDumpDisabled();
#endif  // V8_DUMPLING

  // Make the Worker instance available to the whole thread.
  SetCurrentWorker(this);

  task_runner_ = g_default_platform->GetForegroundTaskRunner(isolate_);
  task_manager_ =
      reinterpret_cast<i::Isolate*>(isolate_)->cancelable_task_manager();

  auto expected = State::kPrepareRunning;
  CHECK(state_.compare_exchange_strong(expected, State::kRunning));

  // The Worker is now ready to receive messages.
  started_semaphore_.Signal();

  {
    Isolate::Scope isolate_scope(isolate_);
    D8Console* console = cppgc::MakeGarbageCollected<D8Console>(
        isolate_->GetCppHeap()->GetAllocationHandle(), isolate_);
    Shell::Initialize(isolate_, console, false);
    PerIsolateData data(isolate_);

    CHECK(context_.IsEmpty());

    {
      HandleScope scope(isolate_);
      Local<Context> context;
      if (Shell::CreateEvaluationContext(isolate_).ToLocal(&context)) {
        context_.Reset(isolate_, context);
        CHECK(!context_.IsEmpty());
      }
    }

    if (!context_.IsEmpty()) {
      {
        bool success;
        PerIsolateData::RealmScope realm_scope(isolate_, context_);
        {
          HandleScope scope(isolate_);
          Local<Context> context = context_.Get(isolate_);
          Context::Scope context_scope(context);

          Local<Object> global = context->Global();
          Local<Value> this_value = External::New(isolate_, this, kWorkerTag);

          Local<FunctionTemplate> postmessage_fun_template =
              FunctionTemplate::New(isolate_, Worker::PostMessageOut,
                                    this_value);
          Local<Function> postmessage_fun;
          if (postmessage_fun_template->GetFunction(context).ToLocal(
                  &postmessage_fun)) {
            global
                ->Set(
                    context,
                    v8::String::NewFromUtf8Literal(
                        isolate_, "postMessage", NewStringType::kInternalized),
                    postmessage_fun)
                .FromJust();
          }

          Local<FunctionTemplate> close_fun_template =
              FunctionTemplate::New(isolate_, Worker::Close, this_value);
          Local<Function> close_fun;
          if (close_fun_template->GetFunction(context).ToLocal(&close_fun)) {
            global
                ->Set(context,
                      v8::String::NewFromUtf8Literal(
                          isolate_, "close", NewStringType::kInternalized),
                      close_fun)
                .FromJust();
          }

          Local<FunctionTemplate> importScripts_fun_template =
              FunctionTemplate::New(isolate_, Worker::ImportScripts,
                                    this_value);
          Local<Function> importScripts_fun;
          if (importScripts_fun_template->GetFunction(context).ToLocal(
                  &importScripts_fun)) {
            global
                ->Set(context,
                      v8::String::NewFromUtf8Literal(
                          isolate_, "importScripts",
                          NewStringType::kInternalized),
                      importScripts_fun)
                .FromJust();
          }

          // First run the script
          Local<String> file_name =
              String::NewFromUtf8Literal(isolate_, "unnamed");
          Local<String> source =
              String::NewFromUtf8(isolate_, script_).ToLocalChecked();
          success =
              Shell::ExecuteSource(isolate_, Shell::Source::FromString(source),
                                   file_name, Shell::kReportExceptions);
        }
        if (!Shell::FinishExecuting(isolate_, context_)) success = false;
        if (success && !IsExecutionTerminatingOrRequested(isolate_)) {
          bool handler_present;
          {
            HandleScope scope(isolate_);
            Local<Context> context = context_.Get(isolate_);
            Context::Scope context_scope(context);
            Local<Object> global = context->Global();
            // Check that there's a message handler
            MaybeLocal<Value> maybe_onmessage = global->Get(
                context,
                String::NewFromUtf8Literal(isolate_, "onmessage",
                                           NewStringType::kInternalized));
            Local<Value> onmessage;
            handler_present =
                maybe_onmessage.ToLocal(&onmessage) && onmessage->IsFunction();
          }
          if (handler_present) {
            // Now wait for messages.
            ProcessMessages();
          }
        }
      }
      Shell::CollectGarbage(isolate_);
    }

    EnterTerminatedState();

    Shell::ResetOnProfileEndListener(isolate_);
    context_.Reset();
    platform::NotifyIsolateShutdown(g_default_platform, isolate_);
  }

  isolate_->Dispose();
  isolate_ = nullptr;

  // Post nullptr to wake the thread waiting on GetMessage() if there is one.
  out_queue_.Enqueue(nullptr);
  out_semaphore_.Signal();
  // Also post an cleanup task to the parent isolate, so that it sees that this
  // worker is terminated and can clean it up in a thread-safe way.
  parent_task_runner_->PostTask(std::make_unique<CleanUpWorkerTask>(
      parent_isolate_, this->shared_from_this()));
}

void Worker::PostMessageOut(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);

  if (info.Length() < 1) {
    ThrowError(isolate, "Invalid argument");
    return;
  }

  Local<Value> message = info[0];
  Local<Value> transfer =
      info.Length() >= 2 ? info[1] : Undefined(isolate).As<Value>();
  std::unique_ptr<SerializationData> data =
      Shell::SerializeValue(isolate, message, transfer);
  if (data) {
    DCHECK(info.Data().As<Value>()->IsExternal());
    Local<External> this_value = info.Data().As<External>();
    Worker* worker = static_cast<Worker*>(this_value->Value(kWorkerTag));

    worker->out_queue_.Enqueue(std::move(data));
    worker->out_semaphore_.Signal();
    worker->parent_task_runner_->PostTask(
        std::make_unique<CheckMessageFromWorkerTask>(
            worker->parent_isolate_, worker->shared_from_this()));
  }
}

void Worker::ImportScripts(const v8::FunctionCallbackInfo<v8::Value>& info) {
  Shell::ExecuteFile(info);
}

void Worker::Close(const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope handle_scope(isolate);
  DCHECK(info.Data().As<Value>()->IsExternal());
  Local<External> this_value = info.Data().As<External>();
  Worker* worker = static_cast<Worker*>(this_value->Value(kWorkerTag));
  worker->Terminate();
}

namespace {

using KeepFlag = base::StrongAlias<struct KeepFlagTag, bool>;

// Match `arg` against `flag`, normalizing '_' to '-' and accepting both '-'
// and '--' for long flags (as well as "--nofoo" for "--no-foo"), matching
// FlagList::SetFlagsFromCommandLine. Returns a pointer to the remainder of
// `arg` after the matched flag name, or nullptr on mismatch.
char* MatchFlagPrefix(char* arg, const char* flag) {
  if (arg == nullptr || arg[0] != '-') return nullptr;
  DCHECK_EQ('-', flag[0]);
  ++flag;
  ++arg;
  auto normalize_char = [](char ch) { return ch == '_' ? '-' : ch; };
  if (*flag == '-') {
    ++flag;
    // The "--" end-of-options separator requires a second '-'.
    if (*flag == '\0') return *arg == '-' ? arg + 1 : nullptr;
    // Long flags ("--foo") accept both "-" and "--" prefixes in `arg`.
    if (*arg == '-') ++arg;
    // Negated flags ("--no-foo") also accept "--nofoo" and "--no_foo".
    if (flag[0] == 'n' && flag[1] == 'o' && flag[2] == '-' && arg[0] == 'n' &&
        arg[1] == 'o') {
      flag += 3;
      arg += 2;
      if (normalize_char(*arg) == '-') ++arg;
    }
  }
  DCHECK_NE('\0', *flag);
  // Match the remaining characters, normalizing '_' in `arg` to '-'.
  while (*flag != '\0') {
    DCHECK_NE('_', *flag);
    if (normalize_char(*arg) != *flag) return nullptr;
    ++flag;
    ++arg;
  }
  return arg;
}

bool FlagMatches(const char* flag, char** arg,
                 KeepFlag keep_flag = KeepFlag{false}) {
  const char* rest = MatchFlagPrefix(*arg, flag);
  if (rest != nullptr && *rest == '\0') {
    if (!keep_flag) {
      *arg = nullptr;
    }
    return true;
  }
  return false;
}

bool FlagWithArgMatches(const char* flag, char** flag_value, int argc,
                        char* argv[], int* i,
                        KeepFlag keep_flag = KeepFlag{false}) {
  char* rest = MatchFlagPrefix(argv[*i], flag);
  if (rest != nullptr) {
    // Match against --flag=value
    if (*rest == '=') {
      *flag_value = rest + 1;
      if (!keep_flag) argv[*i] = nullptr;
      return true;
    }
    // Match against --flag value
    if (*rest == '\0') {
      CHECK_LT(*i, argc - 1);
      if (!keep_flag) argv[*i] = nullptr;
      (*i)++;
      *flag_value = argv[*i];
      if (!keep_flag) argv[*i] = nullptr;
      return true;
    }
  }

  *flag_value = nullptr;
  return false;
}

PRINTF_FORMAT(1, 2)
void ReportFlagWarning(const char* format, ...) {
  base::OS::PrintError("Warning: ");
  va_list args;
  va_start(args, format);
  base::OS::VPrintError(format, args);
  va_end(args);
  base::OS::PrintError("\n");
}

}  // namespace

bool Shell::SetOptions(int argc, char* argv[]) {
  i::v8_flags.flag_processing_mode.Overwrite("abort-on-error");
  options.d8_path = argv[0];
  bool disallow_unsafe_flags = false;
  bool disallow_developer_only_features = false;
  bool flag_processing_mode_explicitly_set = false;
  for (int i = 0; i < argc; i++) {
    char* flag_value = nullptr;
    if (FlagMatches("--", &argv[i])) {
      i++;
      for (; i < argc; i++) {
        options.arguments.push_back(argv[i]);
        argv[i] = nullptr;
      }
      break;
    } else if (FlagMatches("--no-arguments", &argv[i])) {
      options.include_arguments = false;
    } else if (FlagMatches("--simulate-errors", &argv[i])) {
      options.simulate_errors = true;
    } else if (FlagWithArgMatches("--flag-processing-mode", &flag_value, argc,
                                  argv, &i, KeepFlag{true})) {
      if (!flag_processing_mode_explicitly_set) {
        flag_processing_mode_explicitly_set = true;
        if (strcmp(flag_value, "exit-on-error") == 0) {
          check_d8_flag_contradictions = true;
          exit_on_flag_contradictions = true;
        } else if (strcmp(flag_value, "ignore-contradictions") == 0) {
          check_d8_flag_contradictions = false;
          exit_on_flag_contradictions = false;
        } else if (strcmp(flag_value, "abort-on-error") == 0) {
          check_d8_flag_contradictions = true;
          exit_on_flag_contradictions = false;
        }
      }
      // LINT.IfChange(FuzzingImplications)
    } else if (FlagMatches("--fuzzing", &argv[i], KeepFlag{true}) ||
               FlagMatches("--sandbox-fuzzing", &argv[i], KeepFlag{true}) ||
               FlagMatches("--sandbox-trap-fuzzing", &argv[i],
                           KeepFlag{true}) ||
               FlagMatches("--hole-fuzzing", &argv[i], KeepFlag{true}) ||
               FlagMatches("--allow-natives-for-differential-fuzzing", &argv[i],
                           KeepFlag{true})) {
      // Match --fuzzing and all V8 flags that imply --fuzzing. V8 flag
      // implications are only processed later in V8::Initialize(), so we need
      // to manually mirror those implications (including --fuzzing implying
      // --disallow-unsafe-flags) here for d8 option processing.
      i::v8_flags.fuzzing.Set(true);
      disallow_unsafe_flags = true;
      if (!flag_processing_mode_explicitly_set) {
        check_d8_flag_contradictions = false;
      }
      // LINT.ThenChange(/src/flags/flag-definitions.h:FuzzingImplications)
    } else if (FlagMatches("--run-as-security-poc", &argv[i], KeepFlag{true}) ||
               FlagMatches("--run-as-sandbox-security-poc", &argv[i],
                           KeepFlag{true})) {
      // Setting the security poc flag automatically also sets the flag
      // processing mode. We cannot use a regular implication on V8 flags here
      // as we want to prevent --fuzzing or other --flag-processing-mode to
      // override any behavior here.
      flag_processing_mode_explicitly_set = true;
      check_d8_flag_contradictions = true;
      exit_on_flag_contradictions = true;
      // Flag implications are only processed much later, so we need to manually
      // establish this link here.
      disallow_unsafe_flags = true;
      disallow_developer_only_features = true;
      i::v8_flags.flag_processing_mode.Set("exit-on-error");
      // We require `--run-as-security-poc`or `--run-as-sandbox-security-poc` as
      // first parameter to set the flag processing modes properly. The
      // configuration then consistently bails out with exit(-1) for flag
      // contradictions.
      if (i != 1) {
        ReportFlagError("Flag '%s' must be the first parameter.", argv[i]);
      }
    } else if (FlagMatches("--disallow-unsafe-flags", &argv[i],
                           KeepFlag{true})) {
      disallow_unsafe_flags = true;
    } else if (FlagMatches("--disallow-developer-only-features", &argv[i],
                           KeepFlag{true})) {
      disallow_developer_only_features = true;
    } else if (FlagMatches("--version", &argv[i])) {
      printf("V8 version %s\n", V8::GetVersion());
      base::OS::ExitProcess(0);
    } else if (FlagMatches("--shell", &argv[i])) {
      options.interactive_shell = true;
    } else if (FlagMatches("--test", &argv[i])) {
      options.test_shell = true;
    } else if (FlagMatches("--no-test", &argv[i])) {
      options.test_shell = false;
    } else if (FlagMatches("--send-idle-notification", &argv[i])) {
      options.send_idle_notification = true;
    } else if (FlagMatches("--invoke-weak-callbacks", &argv[i])) {
      options.invoke_weak_callbacks = true;
      // TODO(v8:3351): Invoking weak callbacks does not always collect all
      // available garbage.
      options.send_idle_notification = true;
    } else if (FlagMatches("--no-invoke-weak-callbacks", &argv[i])) {
      options.invoke_weak_callbacks = false;
    } else if (FlagMatches("--omit-quit", &argv[i])) {
      options.omit_quit = true;
    } else if (FlagMatches("--no-wait-for-background-tasks", &argv[i])) {
      // TODO(herhut) Remove this flag once wasm compilation is fully
      // isolate-independent.
      options.wait_for_background_tasks = false;
    } else if (FlagMatches("-f", &argv[i], KeepFlag{true})) {
      // Ignore any -f flags for compatibility with other stand-alone
      // JavaScript engines.
      continue;
    } else if (FlagWithArgMatches("-C", &flag_value, argc, argv, &i,
                                  KeepFlag{true})) {
      if (options.cwd.WasSpecified()) {
        FATAL("Only one -C option is allowed.");
      }
      options.cwd = flag_value;
      if (flag_value == argv[i]) {
        // Clear the separate path arg to simplify late -C checks.
        argv[i] = nullptr;
      }
    } else if (FlagMatches("--ignore-unhandled-promises", &argv[i])) {
      options.ignore_unhandled_promises = true;
    } else if (FlagMatches("--throws", &argv[i])) {
      options.expected_to_throw = true;
    } else if (FlagMatches("--no-fail", &argv[i])) {
      options.no_fail = true;
    } else if (FlagMatches("--dump-counters", &argv[i])) {
      options.dump_counters = true;
    } else if (FlagMatches("--dump-counters-nvp", &argv[i])) {
      options.dump_counters_nvp = true;
    } else if (FlagMatches("--dump-system-memory-stats", &argv[i])) {
      options.dump_system_memory_stats = true;
    } else if (FlagWithArgMatches("--icu-data-file", &flag_value, argc, argv,
                                  &i)) {
      options.icu_data_file = flag_value;
    } else if (FlagWithArgMatches("--icu-locale", &flag_value, argc, argv,
                                  &i)) {
      options.icu_locale = flag_value;
#ifdef V8_USE_EXTERNAL_STARTUP_DATA
    } else if (FlagWithArgMatches("--snapshot-blob", &flag_value, argc, argv,
                                  &i)) {
      options.snapshot_blob = flag_value;
#endif  // V8_USE_EXTERNAL_STARTUP_DATA
    } else if (FlagMatches("--cache", &argv[i]) ||
               FlagWithArgMatches("--cache", &flag_value, argc, argv, &i)) {
      if (!flag_value || strcmp(flag_value, "code") == 0) {
        options.compile_options = v8::ScriptCompiler::kNoCompileOptions;
        options.code_cache_options =
            ShellOptions::CodeCacheOptions::kProduceCache;
      } else if (strcmp(flag_value, "none") == 0) {
        options.compile_options = v8::ScriptCompiler::kNoCompileOptions;
        options.code_cache_options = ShellOptions::kNoProduceCache;
      } else if (strcmp(flag_value, "after-execute") == 0) {
        options.compile_options = v8::ScriptCompiler::kNoCompileOptions;
        options.code_cache_options =
            ShellOptions::CodeCacheOptions::kProduceCacheAfterExecute;
      } else if (strcmp(flag_value, "full-code-cache") == 0) {
        options.compile_options = v8::ScriptCompiler::kEagerCompile;
        options.code_cache_options =
            ShellOptions::CodeCacheOptions::kProduceCache;
      } else {
        fprintf(stderr, "Unknown option to --cache.\n");
        return false;
      }
    } else if (FlagMatches("--streaming-compile", &argv[i])) {
      options.streaming_compile = true;
    } else if (FlagMatches("--no-streaming-compile", &argv[i])) {
      options.streaming_compile = false;
    } else if (FlagMatches("--enable-tracing", &argv[i])) {
      options.trace_enabled = true;
    } else if (FlagWithArgMatches("--trace-path", &flag_value, argc, argv,
                                  &i)) {
      options.trace_path = flag_value;
    } else if (FlagWithArgMatches("--trace-config", &flag_value, argc, argv,
                                  &i)) {
      options.trace_config = flag_value;
    } else if (FlagWithArgMatches("--lcov", &flag_value, argc, argv, &i)) {
      options.lcov_file = flag_value;
#ifdef V8_OS_LINUX
    } else if (FlagMatches("--scope-linux-perf-to-mark-measure", &argv[i])) {
      options.scope_linux_perf_to_mark_measure = true;
    } else if (FlagWithArgMatches("--perf-ctl-fd", &flag_value, argc, argv,
                                  &i)) {
      options.perf_ctl_fd = atoi(flag_value);
    } else if (FlagWithArgMatches("--perf-ack-fd", &flag_value, argc, argv,
                                  &i)) {
      options.perf_ack_fd = atoi(flag_value);
#endif  // V8_OS_LINUX
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
    } else if (FlagMatches("--trace-memory-corruption-via-watchpoints",
                           &argv[i])) {
      options.trace_memory_corruption_via_watchpoints = true;
    } else if (FlagMatches("--memory-corruption-via-watchpoints", &argv[i])) {
      options.memory_corruption_via_watchpoints = true;
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
    } else if (FlagMatches("--disable-in-process-stack-traces", &argv[i])) {
      options.disable_in_process_stack_traces = true;
#ifdef V8_OS_POSIX
    } else if (FlagWithArgMatches("--read-from-tcp-port", &flag_value, argc,
                                  argv, &i)) {
      options.read_from_tcp_port = atoi(flag_value);
#endif  // V8_OS_POSIX
    } else if (FlagMatches("--enable-os-system", &argv[i])) {
      options.enable_os_system = true;
    } else if (FlagMatches("--experimental-mock-dom", &argv[i])) {
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
      options.mock_dom = true;
#else
      fprintf(stderr,
              "--experimental-mock-dom needs a d8 built with the GN arg "
              "v8_enable_experimental_mock_dom = true.\n");
      return false;
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
    } else if (FlagMatches("--no-apply-priority", &argv[i])) {
      options.apply_priority = false;
    } else if (FlagWithArgMatches("--thread-pool-size", &flag_value, argc, argv,
                                  &i)) {
      int requested_size = atoi(flag_value);
      int clamped_size = std::clamp(requested_size, 0, 16);
      if (clamped_size != requested_size) {
        ReportFlagWarning("clamping --thread-pool-size from %d to %d",
                          requested_size, clamped_size);
      }
      options.thread_pool_size = clamped_size;
    } else if (FlagMatches("--no-can-block", &argv[i])) {
      options.can_block = false;
    } else if (FlagMatches("--stress-delay-tasks", &argv[i])) {
      // Delay execution of tasks by 0-100ms randomly (based on --random-seed).
      options.stress_delay_tasks = true;
    } else if (FlagMatches("--cpu-profiler", &argv[i])) {
      options.cpu_profiler = true;
    } else if (FlagMatches("--cpu-profiler-print", &argv[i])) {
      options.cpu_profiler = true;
      options.cpu_profiler_print = true;
    } else if (FlagMatches("--stress-deserialize", &argv[i])) {
      options.stress_deserialize = true;
    } else if (FlagMatches("--compile-only", &argv[i])) {
      options.compile_only = true;
    } else if (FlagWithArgMatches("--repeat-compile", &flag_value, argc, argv,
                                  &i)) {
      options.repeat_compile = atoi(flag_value);
    } else if (FlagWithArgMatches("--max-serializer-memory", &flag_value, argc,
                                  argv, &i)) {
      // Value is expressed in MB.
      options.max_serializer_memory = atoi(flag_value) * i::MB;
    } else if (FlagMatches("--bundle", &argv[i])) {
      options.bundle = true;
    } else if (FlagMatches("--bundle-reprl", &argv[i])) {
      options.bundle_reprl = true;
#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
    } else if (FlagMatches("--fuzzilli-enable-builtins-coverage", &argv[i])) {
      options.fuzzilli_enable_builtins_coverage = true;
    } else if (FlagMatches("--no-fuzzilli-enable-builtins-coverage",
                           &argv[i])) {
      options.fuzzilli_enable_builtins_coverage = false;
    } else if (FlagMatches("--fuzzilli-coverage-statistics", &argv[i])) {
      options.fuzzilli_coverage_statistics = true;
#endif
    } else if (FlagMatches("--no-fuzzy-module-file-extensions", &argv[i])) {
      DCHECK(options.fuzzy_module_file_extensions);
      options.fuzzy_module_file_extensions = false;
#if defined(V8_ENABLE_ETW_STACK_WALKING)
    } else if (FlagMatches("--enable-etw-stack-walking", &argv[i])) {
      options.enable_etw_stack_walking = true;
      // This needs to be manually triggered for JIT ETW events to work.
      i::v8_flags.enable_etw_stack_walking.Set(true);
#if defined(V8_ENABLE_SYSTEM_INSTRUMENTATION)
    } else if (FlagMatches("--enable-system-instrumentation", &argv[i])) {
      options.enable_system_instrumentation = true;
      options.trace_enabled = true;
#endif
#if defined(V8_OS_WIN)
      // Guard this bc the flag has a lot of overhead and is not currently used
      // by macos
      i::v8_flags.interpreted_frames_native_stack.Set(true);
#endif
#endif
#if V8_ENABLE_WEBASSEMBLY
    } else if (FlagMatches("--wasm-trap-handler", &argv[i])) {
      options.wasm_trap_handler = true;
    } else if (FlagMatches("--no-wasm-trap-handler", &argv[i])) {
      options.wasm_trap_handler = false;
#endif  // V8_ENABLE_WEBASSEMBLY
    } else if (FlagMatches("--expose-fast-api", &argv[i])) {
      options.expose_fast_api = true;
    } else if (FlagMatches("--print-fuzzing-natives", &argv[i])) {
      options.print_fuzzing_natives = true;
    } else {
#ifdef V8_TARGET_OS_WIN
      Shell::PreProcessUnicodeFilenameArg(argv, i);
#endif
    }
  }

  DCHECK(options.num_isolates);

  const char* usage =
      "Synopsis:\n"
      "  shell [options] [--shell] [<file>...]\n"
      "  d8 [options] [-e <string>] [--shell] [--module|]"
      " <file>...]\n\n"
      "  -e        execute a string in V8\n"
      "  --shell   run an interactive JavaScript shell\n"
      "  --module  execute a file as a JavaScript module\n"
      "  --version print V8 version and exit\n"
      "  -C        set the current working directory before executing "
      "subsequent files\n";
  using HelpOptions = i::FlagList::HelpOptions;
  i::v8_flags.is_standalone_d8_shell.Set(true);
  i::FlagList::SetFlagsFromCommandLine(&argc, argv, true,
                                       HelpOptions(HelpOptions::kExit, usage));
  i::FlagList::ResolveContradictionsWhenFuzzing();

  const auto handle_unsafe_d8_flag = [&](auto& flag) {
    if (!flag.WasSpecified()) return;
    if (disallow_unsafe_flags) {
      if (check_d8_flag_contradictions) {
        ReportFlagError(
            "Command-line provided flag --%s is prohibited by "
            "--disallow-unsafe-flags",
            flag.name());
      } else {
        ReportFlagWarning(
            "resetting d8 flag --%s due to --disallow-unsafe-flags",
            flag.name());
        flag.Reset();
      }
    } else {
      i::v8_flags.test_only_unsafe.Set(true);
    }
  };
  // The flags below represent known unsafe configurations. They are blocked by
  // --disallow-unsafe-flags or marked as test_only_unsafe to mitigate spurious
  // reports due to invalid flag combinations/values. To prevent AI agents
  // and/or fuzzers from using a new unsafe flag, add it to the list below.
  handle_unsafe_d8_flag(options.trace_enabled);
  handle_unsafe_d8_flag(options.trace_config);
  handle_unsafe_d8_flag(options.trace_path);
  handle_unsafe_d8_flag(options.lcov_file);
  handle_unsafe_d8_flag(options.enable_os_system);
  handle_unsafe_d8_flag(options.snapshot_blob);
  handle_unsafe_d8_flag(options.icu_data_file);
  handle_unsafe_d8_flag(options.interactive_shell);
#ifdef V8_OS_LINUX
  handle_unsafe_d8_flag(options.perf_ctl_fd);
  handle_unsafe_d8_flag(options.perf_ack_fd);
  handle_unsafe_d8_flag(options.scope_linux_perf_to_mark_measure);
#endif
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  // Mirror DISALLOW_UNSAFE_FLAG_IF(!sandbox_testing && !sandbox_fuzzing,
  // expose_memory_corruption_api), including flags that imply sandbox_testing
  // or sandbox_fuzzing.
  // LINT.IfChange(MemoryCorruptionApiImplications)
  const bool sandbox_testing_or_fuzzing =
      i::v8_flags.sandbox_testing || i::v8_flags.run_as_sandbox_security_poc ||
      i::v8_flags.sandbox_fuzzing || i::v8_flags.sandbox_trap_fuzzing;
  // LINT.ThenChange(/src/flags/flag-definitions.h:MemoryCorruptionApiImplications)
  if (!sandbox_testing_or_fuzzing) {
    handle_unsafe_d8_flag(options.memory_corruption_via_watchpoints);
    handle_unsafe_d8_flag(options.trace_memory_corruption_via_watchpoints);
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

  const auto handle_developer_only_d8_flag = [&](auto& flag) {
    if (!flag.WasSpecified()) return;
    if (disallow_developer_only_features) {
      if (check_d8_flag_contradictions) {
        ReportFlagError(
            "Command-line provided flag --%s is prohibited by "
            "--disallow-developer-only-features",
            flag.name());
      } else {
        ReportFlagWarning(
            "resetting d8 flag --%s due to --disallow-developer-only-features",
            flag.name());
        flag.Reset();
      }
    } else {
      i::v8_flags.developer_only_features.Set(true);
    }
  };
  // Handle d8-only developer-only flags.
  handle_developer_only_d8_flag(options.dump_counters);
  handle_developer_only_d8_flag(options.dump_counters_nvp);
  handle_developer_only_d8_flag(options.dump_system_memory_stats);
  handle_developer_only_d8_flag(options.simulate_errors);
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  handle_developer_only_d8_flag(
      options.trace_memory_corruption_via_watchpoints);
  if (options.trace_memory_corruption_via_watchpoints) {
    options.memory_corruption_via_watchpoints = true;
  }
  if (options.memory_corruption_via_watchpoints) {
    i::v8_flags.expose_memory_corruption_api.Set(true);
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

#ifdef V8_OS_LINUX
  if (options.scope_linux_perf_to_mark_measure) {
    if (options.perf_ctl_fd == -1 || options.perf_ack_fd == -1) {
      fprintf(stderr,
              "Flag --scope-linux-perf-to-mark-measure requires both "
              "--perf-ctl-fd and --perf-ack-fd\n");
      return false;
    }
    if (!SendPerfControlCommand("disable")) {
      fprintf(stderr, "Failed to initially disable perf control\n");
      return false;
    }
  }
#endif

  if (options.compile_only &&
      options.code_cache_options ==
          ShellOptions::CodeCacheOptions::kProduceCacheAfterExecute) {
    fprintf(stderr,
            "Flag --compile-only is incompatible with --cache=after-execute:\n"
            "  --compile-only: Only parse and compile; do not execute.\n"
            "  --cache=after-execute: Execute first, then serialize and cache "
            "the post-execution state.\n");
    return false;
  }

  if (i::v8_flags.stress_snapshot && options.expose_fast_api &&
      check_d8_flag_contradictions) {
    FATAL("Flag --expose-fast-api is incompatible with --stress-snapshot.");
  }

  if (!i::v8_flags.turbo_fast_api_calls && options.expose_fast_api &&
      check_d8_flag_contradictions) {
    ReportFlagError("Flag --%s is incompatible with --no-turbo-fast-api-calls.",
                    options.expose_fast_api.name());
  }

  if (options.trace_enabled && i::v8_flags.predictable) {
    if (check_d8_flag_contradictions) {
      FATAL("Flag --enable-tracing is incompatible with --predictable.");
    } else {
      ReportFlagWarning(
          "disabling flag --enable-tracing due to conflicting flags");
      options.trace_enabled = false;
    }
  }

  // Set up isolated source groups.
  options.num_isolates = 1;
  for (int i = 1; i < argc; i++) {
    if (argv[i] != nullptr && strcmp(argv[i], "--isolate") == 0) {
      options.num_isolates++;
    }
  }
  if (options.bundle_reprl && options.num_isolates > 1) {
    printf("Error: --bundle-reprl does not support --isolate\n");
    return false;
  }
  options.isolate_sources = new SourceGroup[options.num_isolates];
  internal::g_num_isolates_for_testing = options.num_isolates;
  SourceGroup* current = options.isolate_sources;
  current->Begin(argv, 1);
  for (int i = 1; i < argc; i++) {
    const char* str = argv[i];
    if (strcmp(str, "-C") == 0 || strncmp(str, "-C=", 3) == 0) {
      options.post_filtering_cwd_index = i;
      continue;
    } else if (strcmp(str, "--isolate") == 0) {
      current->End(i);
      current++;
      current->Begin(argv, i + 1);
    } else if (strcmp(str, "--module") == 0 || strcmp(str, "--json") == 0) {
      // Pass on to SourceGroup, which understands these options.
    } else if (strncmp(str, "--", 2) == 0) {
      if (!i::v8_flags.correctness_fuzzer_suppressions) {
        ReportFlagWarning("unknown flag %s.\nTry --help for options", str);
      }
    } else if (strcmp(str, "-e") == 0 && i + 1 < argc) {
      set_script_executed();
    } else if (strncmp(str, "-", 1) != 0) {
      // Not a flag, so it must be a script to execute.
      set_script_executed();
    }
  }
  current->End(argc);

  return true;
}

namespace {

void WaitForAllWorkerAndIsolateThreads(Isolate* isolate) {
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  i_isolate->main_thread_local_heap()->ExecuteMainThreadWhileParked(
      [](const i::ParkedScope& parked) {
        for (int i = 1; i < Shell::options.num_isolates; ++i) {
          if (!Shell::options.bundle) {
            Shell::options.isolate_sources[i].WaitForThread(parked);
          }
        }
        Shell::WaitForRunningWorkers(parked);
      });
}

void JoinAllWorkerAndIsolateThreads(Isolate* isolate) {
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  i_isolate->main_thread_local_heap()->ExecuteMainThreadWhileParked(
      [](const i::ParkedScope& parked) {
        for (int i = 1; i < Shell::options.num_isolates; ++i) {
          if (!Shell::options.bundle) {
            Shell::options.isolate_sources[i].JoinThread(parked);
          }
        }
        Shell::WaitForRunningWorkers(parked);
      });
}

}  // namespace

int Shell::RunMain(v8::Isolate* isolate, bool last_run,
                   std::optional<std::string_view> reprl_script) {
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);

  for (int i = 1; i < options.num_isolates; ++i) {
    if (!options.bundle) {
      options.isolate_sources[i].StartExecuteInThread();
    }
  }

  // The Context object, created inside RunMainIsolate, is used after the method
  // returns in some situations:
  const bool keep_context_alive =
      last_run && (use_interactive_shell() || i::v8_flags.stress_snapshot);
  bool success = RunMainIsolate(isolate, keep_context_alive, reprl_script);
  CollectGarbage(isolate);

  // Park the main thread here to prevent deadlocks in shared GCs when
  // waiting in JoinThread.
  if (last_run) {
    JoinAllWorkerAndIsolateThreads(isolate);
  } else {
    WaitForAllWorkerAndIsolateThreads(isolate);
  }

  // Workers created by the bundles have terminated, so no more bundle modules
  // are needed.
  {
    i::ParkedMutexGuard lock_guard(i_isolate->main_thread_local_isolate(),
                                   bundle_module_files_mutex.Pointer());
    bundle_module_files.clear();
  }
  bundle_anon_module_counter = 0;

  // Other threads have terminated, we can now run the artificial
  // serialize-deserialize pass (which destructively mutates heap state).
  if (success && last_run && i::v8_flags.stress_snapshot) {
    HandleScope handle_scope(isolate);
    static constexpr bool kClearRecompilableData = true;
    auto context = v8::Local<v8::Context>::New(isolate, evaluation_context_);
    i::DirectHandle<i::Context> i_context = Utils::OpenDirectHandle(*context);
    // Stop concurrent compiles before mutating the heap.
    if (i_isolate->concurrent_recompilation_enabled()) {
      i_isolate->optimizing_compile_dispatcher()->StartTearDown();
      i_isolate->optimizing_compile_dispatcher()->FinishTearDown();
    }
#if V8_ENABLE_MAGLEV
    if (i_isolate->maglev_concurrent_dispatcher()->is_enabled()) {
      i_isolate->maglev_concurrent_dispatcher()->AwaitCompileJobs();
    }
#endif  // V8_ENABLE_MAGLEV
    // TODO(jgruber,v8:10500): Don't deoptimize once we support serialization
    // of optimized code.
    i::Deoptimizer::DeoptimizeAll(i_isolate);
    // Trigger GC to better align with production code. Also needed by
    // ClearReconstructableDataForSerialization to not look into dead objects.
    i_isolate->heap()->CollectAllAvailableGarbage(
        i::GarbageCollectionReason::kSnapshotCreator);
    i::Snapshot::ClearReconstructableDataForSerialization(
        i_isolate, kClearRecompilableData);
    i::Snapshot::SerializeDeserializeAndVerifyForTesting(i_isolate, i_context);
  }

  if (Shell::unhandled_promise_rejections_.load() > 0) {
    printf("%i pending unhandled Promise rejection(s) detected.\n",
           Shell::unhandled_promise_rejections_.load());
    success = false;
    // RunMain may be executed multiple times, e.g. in REPRL mode, so we have to
    // reset this counter.
    Shell::unhandled_promise_rejections_.store(0);
  }
  // In order to finish successfully, success must be != expected_to_throw.
  if (Shell::options.no_fail) return 0;
  // Fuzzers aren't expected to use --throws, but may pick it up from testcases.
  // In that case, just ignore the flag.
  if (i::v8_flags.fuzzing && Shell::options.expected_to_throw) return 0;
  return (success == Shell::options.expected_to_throw ? 1 : 0);
}

// Runs each script part of a bundle in the same way as the REPRL loop of a
// fuzzer runs one testcase: run the part in a new context, then reset the
// isolate state. Thus a crash that occurs only after the earlier testcases of a
// REPRL session (including during post-execution cleanup) can be reproduced
// from one file. Returns the result of the last part.
int Shell::RunBundleReprl(v8::Isolate* isolate) {
  std::vector<std::string> scripts;
  bool read_ok = options.isolate_sources[0].ReadBundleReprlScripts(&scripts);
  // Do not start the interactive shell, also when the bundle cannot be read.
  set_script_executed();
  if (!read_ok) return 1;
  int result = 0;
  for (size_t i = 0; i < scripts.size(); ++i) {
    result = RunMain(isolate, /*last_run=*/true, scripts[i]);
    // Keep the last context's isolate state intact if entering --shell.
    if (i + 1 < scripts.size() || !use_interactive_shell()) {
      ResetIsolateStateForReprl(isolate);
    }
  }
  return result;
}

// Runs one script part of a --bundle-reprl bundle in the same way as the REPRL
// branch of SourceGroup::Execute runs one testcase.
bool Shell::ExecuteReprlScript(Isolate* isolate, std::string_view script) {
  HandleScope handle_scope(isolate);
  if (script.size() > size_t{String::kMaxLength}) {
    printf("Error: bundle part too large (%zu bytes)\n", script.size());
    return false;
  }
  Local<String> file_name = String::NewFromUtf8Literal(isolate, "fuzzcode.js");
  Local<String> source =
      String::NewFromUtf8(isolate, script.data(), NewStringType::kNormal,
                          static_cast<int>(script.size()))
          .ToLocalChecked();
  set_script_executed();
  return ExecuteSource(isolate, Source::FromString(source), file_name,
                       kReportExceptions);
}

bool Shell::RunMainIsolate(v8::Isolate* isolate, bool keep_context_alive,
                           std::optional<std::string_view> reprl_script) {
  if (options.lcov_file) {
    debug::Coverage::SelectMode(isolate, debug::CoverageMode::kBlockCount);
  }
  HandleScope scope(isolate);
  Global<Context> global_context;
  {
    Local<Context> context;
    if (!CreateEvaluationContext(isolate).ToLocal(&context)) {
      DCHECK(isolate->IsExecutionTerminating());
      // We must not exit early here in REPRL mode as that would cause the next
      // testcase sent by Fuzzilli to be skipped, which will desynchronize the
      // communication between d8 and Fuzzilli, leading to a crash.
      DCHECK(!fuzzilli_reprl);
      return true;
    }
    global_context.Reset(isolate, context);
    if (keep_context_alive) {
      evaluation_context_.Reset(isolate, context);
    }
  }
  PerIsolateData::RealmScope realm_scope(isolate, global_context);
  bool success = true;
  {
    // We cannot use a Context::Scope here, as it keeps a local handle to the
    // context and SourceGroup::Execute may execute a non-nestable task, e.g. a
    // stackless GC.
    global_context.Get(isolate)->Enter();
    if (reprl_script.has_value()) {
      if (!ExecuteReprlScript(isolate, *reprl_script)) success = false;
    } else {
      if (!options.isolate_sources[0].Execute(isolate)) success = false;
    }
    global_context.Get(isolate)->Exit();
  }
  if (!FinishExecuting(isolate, global_context)) success = false;
#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  // Reset watchpoints and release watched objects once script execution
  // finishes so post-execution harness steps (e.g. `WriteLcovData`,
  // `CollectGarbage` with `--invoke-weak-callbacks`, `--stress-snapshot`),
  // subsequent REPRL/stress iterations, and `--cache=code` temporary isolate
  // disposal do not run with active watchpoints or stale global handles.
  if (options.memory_corruption_via_watchpoints) {
    ResetAllHardwareWatchpoints();
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  WriteLcovData(isolate, options.lcov_file);
  return success;
}

void Shell::CollectGarbage(Isolate* isolate) {
  if (options.send_idle_notification) {
    isolate->ContextDisposedNotification(
        v8::ContextDependants::kSomeDependants);
  }
  if (options.invoke_weak_callbacks) {
    // By sending a low memory notifications, we will try hard to collect all
    // garbage and will therefore also invoke all weak callbacks of actually
    // unreachable persistent handles.
    isolate->LowMemoryNotification();
  }
}

namespace {

// Concurrent compilation doesn't post a task when a job finishes; instead it
// requests an interrupt which finalizes the job the next time JavaScript runs.
// Since we might not run any JavaScript any more, wait for the jobs and install
// their code explicitly. Returns true if any job was finalized.
bool FinalizeBackgroundCompilationJobs(i::Isolate* i_isolate) {
  i_isolate->WaitForConcurrentOptimizationJobs();
  // Note that we must not handle the interrupts instead: we're not running
  // JavaScript and there's no current context, which the handlers of the other
  // interrupts (e.g. the API interrupt the inspector uses for pausing) rely on.
  i::StackGuard* stack_guard = i_isolate->stack_guard();
  bool has_finished_jobs = false;
  if (stack_guard->CheckInstallCode()) {
    stack_guard->ClearInstallCode();
    i_isolate->optimizing_compile_dispatcher()->InstallOptimizedFunctions();
    has_finished_jobs = true;
  }
#ifdef V8_ENABLE_MAGLEV
  if (stack_guard->CheckInstallMaglevCode()) {
    stack_guard->ClearInstallMaglevCode();
    i_isolate->maglev_concurrent_dispatcher()->FinalizeFinishedJobs();
    has_finished_jobs = true;
  }
#endif  // V8_ENABLE_MAGLEV
  return has_finished_jobs;
}

bool ProcessMessages(
    Isolate* isolate,
    const std::function<platform::MessageLoopBehavior()>& behavior,
    bool wait_for_background_tasks = false) {
  // TODO(marja): now we need to pass the MessageLoopBehavior and
  // wait_for_background_tasks separately - can they be merged?

  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  i::SaveAndSwitchContext saved_context(i_isolate, {});
  SealHandleScope shs(isolate);

  if (isolate->IsExecutionTerminating()) return true;
  TryCatch try_catch(isolate);
  try_catch.SetVerbose(true);
  bool exit_with_success = true;

  auto handle_termination = [&]() {
    if (!isolate->IsExecutionTerminating()) return false;
    // Re-request termination before `try_catch` clears the termination
    // exception on exit so callers such as Worker::ExecuteInThread observe that
    // execution was terminated.
    isolate->TerminateExecution();
    return true;
  };

  while (true) {
    bool ran_a_task =
        v8::platform::PumpMessageLoop(g_default_platform, isolate, behavior());
    if (handle_termination()) return exit_with_success;
    if (try_catch.HasCaught()) {
      exit_with_success = false;
      try_catch.Reset();
    }
    if (ran_a_task) MicrotasksScope::PerformCheckpoint(isolate);
    if (handle_termination()) return exit_with_success;

    // In predictable mode we push all background tasks into the foreground
    // task queue of the {kProcessGlobalPredictablePlatformWorkerTaskQueue}
    // isolate. We execute all background tasks after running one foreground
    // task.
    if (i::v8_flags.predictable) {
      TryCatch inner_try_catch(isolate);
      inner_try_catch.SetVerbose(true);
      while (v8::platform::PumpMessageLoop(
          g_default_platform, kProcessGlobalPredictablePlatformWorkerTaskQueue,
          platform::MessageLoopBehavior::kDoNotWait)) {
        ran_a_task = true;
        if (handle_termination()) return exit_with_success;
        if (inner_try_catch.HasCaught()) return false;
      }
    }

    if (!ran_a_task) {
      if (!wait_for_background_tasks) break;
      if (!FinalizeBackgroundCompilationJobs(i_isolate)) break;
      if (handle_termination()) {
        return exit_with_success;
      }
      DCHECK(!try_catch.HasCaught());
    }
  }
  if (g_default_platform->IdleTasksEnabled(isolate)) {
    v8::platform::RunIdleTasks(g_default_platform, isolate,
                               50.0 / base::Time::kMillisecondsPerSecond);
    if (handle_termination()) return exit_with_success;
    if (try_catch.HasCaught()) return false;
  }
  return exit_with_success;
}
}  // anonymous namespace

bool Shell::CompleteMessageLoop(Isolate* isolate) {
  auto get_waiting_behaviour = [isolate]() {
    if (options.wait_for_background_tasks &&
        isolate->HasPendingBackgroundTasks()) {
      return platform::MessageLoopBehavior::kWaitForWork;
    }
    if (PerIsolateData::Get(isolate)->HasRunningSubscribedWorkers()) {
      return platform::MessageLoopBehavior::kWaitForWork;
    }
    if (options.mock_dom && Shell::HasPendingMockDOMWork(isolate)) {
      return platform::MessageLoopBehavior::kWaitForWork;
    }
    return platform::MessageLoopBehavior::kDoNotWait;
  };
  if (i::v8_flags.predictable) {
    bool ran_tasks = ProcessMessages(
        isolate, [] { return platform::MessageLoopBehavior::kDoNotWait; });
    if (get_waiting_behaviour() ==
        platform::MessageLoopBehavior::kWaitForWork) {
      FATAL(
          "There is outstanding work after executing all tasks in predictable "
          "mode -- this would deadlock.");
    }
    return ran_tasks;
  }
  return ProcessMessages(isolate, get_waiting_behaviour,
                         options.wait_for_background_tasks);
}

bool Shell::FinishExecuting(Isolate* isolate, const Global<Context>& context) {
  if (!CompleteMessageLoop(isolate)) return false;
  HandleScope scope(isolate);
  // We cannot use a Context::Scope here, as it keeps a local handle to the
  // context and HandleUnhandledPromiseRejections may execute a non-nestable
  // task, e.g. a stackless GC.
  context.Get(isolate)->Enter();
  bool result = HandleUnhandledPromiseRejections(isolate);
  context.Get(isolate)->Exit();
  return result;
}

bool Shell::EmptyMessageQueues(Isolate* isolate) {
  return ProcessMessages(
      isolate, []() { return platform::MessageLoopBehavior::kDoNotWait; });
}

bool Shell::HandleUnhandledPromiseRejections(Isolate* isolate) {
  if (options.ignore_unhandled_promises) return true;
  PerIsolateData* data = PerIsolateData::Get(isolate);
  int count = data->HandleUnhandledPromiseRejections();
  Shell::unhandled_promise_rejections_.store(
      Shell::unhandled_promise_rejections_.load() + count);
  return count == 0;
}

class Serializer : public ValueSerializer::Delegate {
 public:
  explicit Serializer(Isolate* isolate)
      : isolate_(isolate),
        serializer_(isolate, this,
                    ValueSerializer::SharedImmutableArrayBufferMode::kEnabled),
        current_memory_usage_(0) {}

  Serializer(const Serializer&) = delete;
  Serializer& operator=(const Serializer&) = delete;

  Maybe<bool> WriteValue(Local<Context> context, Local<Value> value,
                         Local<Value> transfer) {
    bool ok;
    DCHECK(!data_);
    data_.reset(new SerializationData);
    if (!PrepareTransfer(context, transfer).To(&ok)) {
      return Nothing<bool>();
    }
    serializer_.WriteHeader();

    if (!serializer_.WriteValue(context, value).To(&ok)) {
      data_.reset();
      return Nothing<bool>();
    }

    if (!FinalizeTransfer().To(&ok)) {
      return Nothing<bool>();
    }

    std::pair<uint8_t*, size_t> pair = serializer_.Release();
    data_->data_.reset(pair.first);
    data_->size_ = pair.second;
    data_->shared_immutable_backing_stores_ =
        serializer_.ReleaseSharedImmutableBackingStores();
    return Just(true);
  }

  std::unique_ptr<SerializationData> Release() { return std::move(data_); }

  void AppendBackingStoresTo(std::vector<std::shared_ptr<BackingStore>>* to) {
    to->insert(to->end(), std::make_move_iterator(backing_stores_.begin()),
               std::make_move_iterator(backing_stores_.end()));
    backing_stores_.clear();
  }

 protected:
  // Implements ValueSerializer::Delegate.
  void ThrowDataCloneError(Local<String> message) override {
    ThrowException(isolate_, Exception::Error(message));
  }

  Maybe<uint32_t> GetSharedArrayBufferId(
      Isolate* isolate, Local<SharedArrayBuffer> shared_array_buffer) override {
    DCHECK_NOT_NULL(data_);
    for (size_t index = 0; index < shared_array_buffers_.size(); ++index) {
      if (shared_array_buffers_[index] == shared_array_buffer) {
        return Just<uint32_t>(static_cast<uint32_t>(index));
      }
    }

    size_t index = shared_array_buffers_.size();
    shared_array_buffers_.emplace_back(isolate_, shared_array_buffer);
    data_->sab_backing_stores_.push_back(
        shared_array_buffer->GetBackingStore());
    return Just<uint32_t>(static_cast<uint32_t>(index));
  }

  Maybe<uint32_t> GetWasmModuleTransferId(
      Isolate* isolate, Local<WasmModuleObject> module) override {
    DCHECK_NOT_NULL(data_);
    for (size_t index = 0; index < wasm_modules_.size(); ++index) {
      if (wasm_modules_[index] == module) {
        return Just<uint32_t>(static_cast<uint32_t>(index));
      }
    }

    size_t index = wasm_modules_.size();
    wasm_modules_.emplace_back(isolate_, module);
    data_->compiled_wasm_modules_.push_back(module->GetCompiledModule());
    return Just<uint32_t>(static_cast<uint32_t>(index));
  }

  void* ReallocateBufferMemory(void* old_buffer, size_t size,
                               size_t* actual_size) override {
    // Not accurate, because we don't take into account reallocated buffers,
    // but this is fine for testing.
    current_memory_usage_ += size;
    if (current_memory_usage_ > Shell::options.max_serializer_memory) {
      return nullptr;
    }

    void* result = base::Realloc(old_buffer, size);
    *actual_size = result ? size : 0;
    return result;
  }

  void FreeBufferMemory(void* buffer) override { base::Free(buffer); }

  bool AdoptSharedValueConveyor(Isolate* isolate,
                                SharedValueConveyor&& conveyor) override {
    data_->shared_value_conveyor_.emplace(std::move(conveyor));
    return true;
  }

 private:
  Maybe<bool> PrepareTransfer(Local<Context> context, Local<Value> transfer) {
    if (transfer->IsArray()) {
      Local<Array> transfer_array = transfer.As<Array>();
      uint32_t length = transfer_array->Length();
      for (uint32_t i = 0; i < length; ++i) {
        Local<Value> element;
        if (transfer_array->Get(context, i).ToLocal(&element)) {
          if (!element->IsArrayBuffer()) {
            ThrowError(isolate_,
                       "Transfer array elements must be an ArrayBuffer");
            return Nothing<bool>();
          }

          Local<ArrayBuffer> array_buffer = element.As<ArrayBuffer>();

          if (std::find(array_buffers_.begin(), array_buffers_.end(),
                        array_buffer) != array_buffers_.end()) {
            ThrowError(
                isolate_,
                "ArrayBuffer occurs in the transfer array more than once");
            return Nothing<bool>();
          }

          serializer_.TransferArrayBuffer(
              static_cast<uint32_t>(array_buffers_.size()), array_buffer);
          array_buffers_.emplace_back(isolate_, array_buffer);
        } else {
          return Nothing<bool>();
        }
      }
      return Just(true);
    } else if (transfer->IsUndefined()) {
      return Just(true);
    } else {
      ThrowError(isolate_, "Transfer list must be an Array or undefined");
      return Nothing<bool>();
    }
  }

  Maybe<bool> FinalizeTransfer() {
    for (const auto& global_array_buffer : array_buffers_) {
      Local<ArrayBuffer> array_buffer =
          Local<ArrayBuffer>::New(isolate_, global_array_buffer);
      if (!array_buffer->IsDetachable()) {
        ThrowError(
            isolate_,
            "ArrayBuffer is not detachable and could not be transferred");
        return Nothing<bool>();
      }

      auto backing_store = array_buffer->GetBackingStore();
      data_->backing_stores_.push_back(std::move(backing_store));
      if (array_buffer->Detach(v8::Local<v8::Value>()).IsNothing()) {
        return Nothing<bool>();
      }
    }

    return Just(true);
  }

  // This must come before ValueSerializer as it caches this value.
  Isolate* isolate_;
  ValueSerializer serializer_;
  std::unique_ptr<SerializationData> data_;
  std::vector<Global<ArrayBuffer>> array_buffers_;
  std::vector<Global<SharedArrayBuffer>> shared_array_buffers_;
  std::vector<Global<WasmModuleObject>> wasm_modules_;
  std::vector<std::shared_ptr<v8::BackingStore>> backing_stores_;
  size_t current_memory_usage_;
};

class Deserializer : public ValueDeserializer::Delegate {
 public:
  Deserializer(Isolate* isolate, std::unique_ptr<SerializationData> data)
      : isolate_(isolate),
        deserializer_(isolate, data->data(), data->size(), this),
        data_(std::move(data)) {
    deserializer_.SetSupportsLegacyWireFormat(true);
    deserializer_.SetSharedImmutableBackingStores(
        data_->shared_immutable_backing_stores());
  }

  Deserializer(const Deserializer&) = delete;
  Deserializer& operator=(const Deserializer&) = delete;

  MaybeLocal<Value> ReadValue(Local<Context> context) {
    bool read_header;
    if (!deserializer_.ReadHeader(context).To(&read_header)) {
      return MaybeLocal<Value>();
    }

    uint32_t index = 0;
    for (const auto& backing_store : data_->backing_stores()) {
      Local<ArrayBuffer> array_buffer =
          ArrayBuffer::New(isolate_, std::move(backing_store));
      deserializer_.TransferArrayBuffer(index++, array_buffer);
    }

    return deserializer_.ReadValue(context);
  }

  MaybeLocal<SharedArrayBuffer> GetSharedArrayBufferFromId(
      Isolate* isolate, uint32_t clone_id) override {
    DCHECK_NOT_NULL(data_);
    if (clone_id < data_->sab_backing_stores().size()) {
      return SharedArrayBuffer::New(
          isolate_, std::move(data_->sab_backing_stores().at(clone_id)));
    }
    return MaybeLocal<SharedArrayBuffer>();
  }

  MaybeLocal<WasmModuleObject> GetWasmModuleFromId(
      Isolate* isolate, uint32_t transfer_id) override {
    DCHECK_NOT_NULL(data_);
    if (transfer_id >= data_->compiled_wasm_modules().size()) return {};
    return WasmModuleObject::FromCompiledModule(
        isolate_, data_->compiled_wasm_modules().at(transfer_id));
  }

  const SharedValueConveyor* GetSharedValueConveyor(Isolate* isolate) override {
    DCHECK_NOT_NULL(data_);
    if (data_->shared_value_conveyor()) {
      return &data_->shared_value_conveyor().value();
    }
    return nullptr;
  }

 private:
  Isolate* isolate_;
  ValueDeserializer deserializer_;
  std::unique_ptr<SerializationData> data_;
};

class D8Testing {
 public:
  /**
   * Get the number of runs of a given test that is required to get the full
   * stress coverage.
   */
  static int GetStressRuns() {
    if (i::v8_flags.stress_runs != 0) return i::v8_flags.stress_runs;
#ifdef DEBUG
    // In debug mode the code runs much slower so stressing will only make two
    // runs.
    return 2;
#else
    return 5;
#endif
  }

  /**
   * Force deoptimization of all functions.
   */
  static void DeoptimizeAll(Isolate* isolate) {
    i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
    i::HandleScope scope(i_isolate);
    i::Deoptimizer::DeoptimizeAll(i_isolate);
  }
};

std::unique_ptr<SerializationData> Shell::SerializeValue(
    Isolate* isolate, Local<Value> value, Local<Value> transfer) {
  bool ok;
  Local<Context> context = isolate->GetCurrentContext();
  Serializer serializer(isolate);
  std::unique_ptr<SerializationData> data;
  if (serializer.WriteValue(context, value, transfer).To(&ok)) {
    data = serializer.Release();
  }
  return data;
}

MaybeLocal<Value> Shell::DeserializeValue(
    Isolate* isolate, std::unique_ptr<SerializationData> data) {
  Local<Context> context = isolate->GetCurrentContext();
  Deserializer deserializer(isolate, std::move(data));
  return deserializer.ReadValue(context);
}

void Shell::AddRunningWorker(std::shared_ptr<Worker> worker) {
  workers_mutex_.Pointer()->AssertHeld();  // caller should hold the mutex.
  running_workers_.insert(worker);
}

void Shell::RemoveRunningWorker(std::shared_ptr<Worker> worker) {
  base::MutexGuard lock_guard(workers_mutex_.Pointer());
  running_workers_.erase(worker);
  // Drop the caller's reference while still holding the workers_mutex_. If this
  // was the last reference, the Worker is destroyed here on the worker thread.
  // Doing this under the mutex ensures that the destruction (including freeing
  // any ArrayBuffer backing stores still held in its message queues) happens
  // before WaitForRunningWorkers() acquires the mutex on the main thread, and
  // therefore before V8 is disposed. Otherwise, the worker would no longer be
  // in running_workers_, so the main thread would not join its thread, and the
  // destruction could race with V8::Dispose().
  worker.reset();
}

void Shell::WaitForRunningWorkers(const i::ParkedScope& parked) {
  // Make a copy of running_workers_, because we don't want to call
  // Worker::Terminate while holding the workers_mutex_ lock. Otherwise, if a
  // worker is about to create a new Worker, it would deadlock.
  std::unordered_set<std::shared_ptr<Worker>> workers_copy;
  {
    base::MutexGuard lock_guard(workers_mutex_.Pointer());
    allow_new_workers_ = false;
    workers_copy.swap(running_workers_);
  }

  for (auto& worker : workers_copy) {
    worker->TerminateAndWaitForThread(parked);
  }

  // Now that all workers are terminated, we can re-enable Worker creation.
  base::MutexGuard lock_guard(workers_mutex_.Pointer());
  DCHECK(running_workers_.empty());
  allow_new_workers_ = true;
}

namespace {

#ifdef V8_OS_POSIX
void d8_sigterm_handler(int signal, siginfo_t* info, void* context) {
  // Dump stacktraces when terminating d8 instances with SIGTERM.
  // SIGKILL is not intercepted.
  if (signal == SIGTERM) {
    FATAL("d8: Received SIGTERM signal (likely due to a TIMEOUT)\n");
  } else {
    UNREACHABLE();
  }
}
#endif  // V8_OS_POSIX

void d8_install_sigterm_handler() {
#ifdef V8_OS_POSIX
  CHECK(!i::v8_flags.fuzzing);
  struct sigaction sa;
  sa.sa_sigaction = d8_sigterm_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if (sigaction(SIGTERM, &sa, NULL) == -1) {
    FATAL("Could not install SIGTERM handler");
  }
#endif  // V8_OS_POSIX
}

void ConfigurePartitionAllocIfEnabled() {
#if defined(V8_ENABLE_PARTITION_ALLOC)
#if PA_BUILDFLAG(USE_PARTITION_ALLOC_AS_MALLOC)
  allocator_shim::ConfigurePartitionsForTesting();
  allocator_shim::internal::PartitionAllocMalloc::Allocator()
      ->EnableThreadCacheIfSupported();
  // Use the same limits Chrome uses for the foreground mode.
  static constexpr size_t kThreadCacheLargeSizeThreshold = 1 << 15;
  ::partition_alloc::ThreadCache::SetLargestCachedSize(
      kThreadCacheLargeSizeThreshold);
  // Adjust slot span ring size to 1024. Keep it aligned with constants in
  // partition_alloc_constants.h
  static constexpr int kForegroundMaxEmptySlotSpansDirtyBytesShift = 2;
  static constexpr int kSlotSpanRingSize = 1 << 10;
  allocator_shim::internal::PartitionAllocMalloc::Allocator()
      ->AdjustSlotSpanRing(kSlotSpanRingSize,
                           kForegroundMaxEmptySlotSpansDirtyBytesShift);
#endif  // PA_BUILDFLAG(USE_PARTITION_ALLOC_AS_MALLOC)
#endif  // defined(V8_ENABLE_PARTITION_ALLOC)
}

}  // namespace

int Shell::Main(int argc, char* argv[]) {
  ConfigurePartitionAllocIfEnabled();
  v8::base::EnsureConsoleOutput();

  // TODO(40925855): Enable this more broadly outside of d8.
  // - Android is disabled for now as test bots run OS versions <17 that do not
  //   support the user space zero segment.
  // - Windows is disabled because 64-bit bottom-up ASLR can place early OS
  //   mappings in [2GB, 4GB) before PartitionAlloc initializes.
#if defined(V8_ENABLE_PARTITION_ALLOC)
#if PA_BUILDFLAG(ENABLE_USER_SPACE_ZERO_SEGMENT) && !defined(V8_OS_ANDROID) && \
    !defined(V8_OS_WIN)
  i::v8_flags.sandbox_prohibit_insecure_mode.Set(true);
#endif  // PA_BUILDFLAG(ENABLE_USER_SPACE_ZERO_SEGMENT) &&
        // !defined(V8_OS_ANDROID) && !defined(V8_OS_WIN)
#endif  // defined(V8_ENABLE_PARTITION_ALLOC)

  if (!v8::Shell::SetOptions(argc, argv)) return 1;

  if (options.print_fuzzing_natives) {
    i::FlagList::EnforceFlagImplications();
    i::StdoutStream os;
    i::Runtime::PrintFuzzingNatives(os);
    return 0;
  }

#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
  if (v8::Shell::options.memory_corruption_via_watchpoints) {
    bool enable_tracing =
        v8::Shell::options.trace_memory_corruption_via_watchpoints;
    SetupForHardwareWatchpoints(enable_tracing);
  }
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

  if (!i::v8_flags.fuzzing) d8_install_sigterm_handler();

  if (!v8::V8::InitializeICUDefaultLocation(argv[0], options.icu_data_file)) {
    fprintf(stderr, "%s: Failed to initialize ICU\n", argv[0]);
    return 1;
  }

#ifdef V8_OS_DARWIN
  if (options.apply_priority) {
    struct task_category_policy category = {.role =
                                                TASK_FOREGROUND_APPLICATION};
    task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY,
                    (task_policy_t)&category, TASK_CATEGORY_POLICY_COUNT);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  }
#endif

#ifdef V8_INTL_SUPPORT
  if (options.icu_locale != nullptr) {
    icu::Locale locale(options.icu_locale);
    UErrorCode error_code = U_ZERO_ERROR;
    icu::Locale::setDefault(locale, error_code);
  }
#endif  // V8_INTL_SUPPORT

  v8::platform::InProcessStackDumping in_process_stack_dumping =
      options.disable_in_process_stack_traces
          ? v8::platform::InProcessStackDumping::kDisabled
          : v8::platform::InProcessStackDumping::kEnabled;

  std::ofstream trace_file;
  std::unique_ptr<platform::tracing::TracingController> tracing;
  if (options.trace_enabled && !i::v8_flags.predictable) {
    tracing = std::make_unique<platform::tracing::TracingController>();

    if (!options.enable_etw_stack_walking) {
      const char* trace_path = options.trace_path ? options.trace_path :
      // Default to protobuf format when Perfetto is used and without json
      // export.
#if defined(V8_USE_PERFETTO) && !defined(V8_USE_PERFETTO_JSON_EXPORT)
                                                  "v8_trace.pb";
#else
                                                  "v8_trace.json";
#endif  // defined(V8_USE_PERFETTO) && !defined(V8_USE_PERFETTO_JSON_EXPORT)
      trace_file.open(trace_path);
      if (!trace_file.good()) {
        printf("Cannot open trace file '%s' for writing: %s.\n", trace_path,
               strerror(errno));
        return 1;
      }
    }

#ifdef V8_USE_PERFETTO
    // Set up the in-process backend that the tracing controller will connect
    // to.
    perfetto::TracingInitArgs init_args;
    init_args.backends = perfetto::BackendType::kInProcessBackend;
    perfetto::Tracing::Initialize(init_args);

    tracing->InitializeForPerfetto(&trace_file);
#else
    platform::tracing::TraceBuffer* trace_buffer = nullptr;
#if defined(V8_ENABLE_SYSTEM_INSTRUMENTATION)
    if (options.enable_system_instrumentation) {
      trace_buffer =
          platform::tracing::TraceBuffer::CreateTraceBufferRingBuffer(
              platform::tracing::TraceBuffer::kRingBufferChunks,
              platform::tracing::TraceWriter::
                  CreateSystemInstrumentationTraceWriter());
    }
#endif  // V8_ENABLE_SYSTEM_INSTRUMENTATION
    if (!trace_buffer) {
      trace_buffer =
          platform::tracing::TraceBuffer::CreateTraceBufferRingBuffer(
              platform::tracing::TraceBuffer::kRingBufferChunks,
              platform::tracing::TraceWriter::CreateJSONTraceWriter(
                  trace_file));
    }
    tracing->Initialize(trace_buffer);
#endif  // V8_USE_PERFETTO
  }

  v8::SandboxHardwareSupport::InitializeBeforeThreadCreation();

  platform::tracing::TracingController* tracing_controller = tracing.get();
  if (i::v8_flags.single_threaded) {
    g_platform = v8::platform::NewSingleThreadedDefaultPlatform(
        v8::platform::IdleTaskSupport::kEnabled, in_process_stack_dumping,
        std::move(tracing));
  } else {
    g_platform = v8::platform::NewDefaultPlatform(
        options.thread_pool_size, v8::platform::IdleTaskSupport::kEnabled,
        in_process_stack_dumping, std::move(tracing),
        options.apply_priority ? v8::platform::PriorityMode::kApply
                               : v8::platform::PriorityMode::kDontApply);
  }
  // The platform is owned by wrapper platform despite the `std::move` below.
  START_IGNORE_LIFETIME_SAFETY_WARNINGS()
  g_default_platform = g_platform.get();
  END_IGNORE_LIFETIME_SAFETY_WARNINGS()
  if (i::v8_flags.predictable) {
    g_platform = MakePredictablePlatform(std::move(g_platform));
  }
  if (options.stress_delay_tasks) {
    int64_t random_seed = i::v8_flags.fuzzer_random_seed;
    if (!random_seed) random_seed = i::v8_flags.random_seed;
    // If random_seed is still 0 here, the {DelayedTasksPlatform} will choose a
    // random seed.
    g_platform = MakeDelayedTasksPlatform(std::move(g_platform), random_seed);
  }

  v8::V8::InitializePlatform(g_platform.get());

  // Disable flag freezing if we are producing a code cache, because for that we
  // modify v8_flags.hash_seed (below).
  if (options.code_cache_options != ShellOptions::kNoProduceCache) {
    i::v8_flags.freeze_flags_after_init.Set(false);
  }

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
  // IMPORTANT: order-sensitive, see cov.cc. With inline-bool-flag coverage,
  // the coverage of crashing executions has to be flushed from signal handlers.
  // They must be installed after the in-process stack dumping handlers
  // (installed when creating the platform above), which do not forward signals
  // to previous handlers, before V8::Initialize(), which installs the sandbox
  // crash filter in sandbox testing/fuzzing mode, and before the Wasm trap
  // handler (installed below), which forwards non-Wasm faults to the previous
  // handler.
  sanitizer_cov_install_crash_flush_handlers();
#endif  // defined(V8_FUZZILLI) || defined(V8_REDLINE)

  v8::V8::Initialize();
  if (options.snapshot_blob) {
    v8::V8::InitializeExternalStartupDataFromFile(options.snapshot_blob);
  } else {
    v8::V8::InitializeExternalStartupData(argv[0]);
  }
#ifdef V8_ENABLE_SANDBOX
#ifdef V8_ENABLE_PARTITION_ALLOC
  v8::V8::SetInSandboxAllocator(
      std::make_shared<PAInSandboxAllocator>(i::Sandbox::current()));
#endif  // V8_ENABLE_PARTITION_ALLOC
#endif  // V8_ENABLE_SANDBOX

  int result = 0;
  Isolate::CreateParams create_params = GetDefaultIsolateCreateParams();
  std::unique_ptr<v8::ArrayBuffer::Allocator> default_allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  MockArrayBufferAllocator mock_arraybuffer_allocator(default_allocator.get());
  const size_t memory_limit =
      i::v8_flags.mock_arraybuffer_allocator_limit * options.num_isolates;
  MockArrayBufferAllocatorWithLimit mock_arraybuffer_allocator_with_limit(
      default_allocator.get(),
      memory_limit >= i::v8_flags.mock_arraybuffer_allocator_limit
          ? memory_limit
          : std::numeric_limits<size_t>::max());
#ifdef V8_OS_LINUX
  MultiMappedAllocator multi_mapped_mock_allocator(default_allocator.get());
#endif  // V8_OS_LINUX
  if (i::v8_flags.mock_arraybuffer_allocator) {
    if (memory_limit) {
      Shell::array_buffer_allocator = &mock_arraybuffer_allocator_with_limit;
    } else {
      Shell::array_buffer_allocator = &mock_arraybuffer_allocator;
    }
#ifdef V8_OS_LINUX
  } else if (i::v8_flags.multi_mapped_mock_allocator) {
    Shell::array_buffer_allocator = &multi_mapped_mock_allocator;
#endif  // V8_OS_LINUX
  } else {
    Shell::array_buffer_allocator = default_allocator.get();
  }
  create_params.array_buffer_allocator = Shell::array_buffer_allocator;
#ifdef ENABLE_VTUNE_JIT_INTERFACE
  if (i::v8_flags.enable_vtunejit) {
    create_params.code_event_handler = vTune::GetVtuneCodeEventHandler();
  }
#endif  // ENABLE_VTUNE_JIT_INTERFACE

  Shell::counter_map_ = new CounterMap();
  if (options.dump_counters || options.dump_counters_nvp ||
      i::v8_flags.trace_number_string_cache ||
      i::TracingFlags::is_gc_stats_enabled() ||
      i::v8_flags.map_counters[0] != '\0') {
    create_params.counter_lookup_callback = LookupCounter;
    create_params.create_histogram_callback = CreateHistogram;
    create_params.add_histogram_sample_callback = AddHistogramSample;
  }

#if V8_ENABLE_WEBASSEMBLY
  // TODO(429173713): currently we need to disable the trap handler if hardware
  // sandboxing is active and the kernel version is too old.
  if (!i::HardwareSandboxingDisabledOrSupportsSignalDeliveryInSandbox()) {
    fprintf(stderr, "Disabling Wasm trap handler as the kernel is too old\n");
    options.wasm_trap_handler = false;
  }

  if (V8_TRAP_HANDLER_SUPPORTED && options.wasm_trap_handler) {
    constexpr bool kUseDefaultTrapHandler = true;
    if (!v8::V8::EnableWebAssemblyTrapHandler(kUseDefaultTrapHandler)) {
      FATAL("Could not register trap handler");
    }
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  if (i::v8_flags.experimental) {
    // This message is printed to stderr so that it is also visible in
    // Clusterfuzz reports.
    fprintf(stderr,
            "V8 is running with experimental features enabled. Stability and "
            "security will suffer.\n");
  }

  if (i::v8_flags.test_only_unsafe) {
    fprintf(stderr,
            "V8 is running with an unsupported configuration. Important "
            "subsystems are mocked or disabled, or unsupported features / "
            "modes are enabled. Bugs reported under this configuration will "
            "be considered invalid.\n");
  }

  if (i::v8_flags.developer_only_features) {
    fprintf(stderr,
            "V8 is running with developer-only features enabled. Stability and "
            "security will suffer.\n");
  }

  Isolate* isolate = Isolate::New(create_params);

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)

  if (options.fuzzilli_enable_builtins_coverage) {
    uint32_t count = i::BasicBlockProfiler::Get()->GetBuiltinsBlockCount(
        reinterpret_cast<i::Isolate*>(isolate));
    if (count > 0) {
      cov_init_builtins_edges(count);
    }
  }

  if (i::v8_flags.fuzzilli_enable_optimized_code_coverage) {
#if defined(V8_REDLINE)
    cov_init_optimized_code_edges(kRedlineNumOptimizedCodeEdges);
#else
    cov_init_optimized_code_edges(kFuzzilliNumOptimizedCodeEdges);
#endif  // defined(V8_REDLINE)
  }

  // Let the parent process (Fuzzilli) know we are ready.
  char helo[] = "HELO";
  if (write(REPRL_CWFD, helo, 4) != 4 || read(REPRL_CRFD, helo, 4) != 4) {
    fuzzilli_reprl = false;
  }

  if (memcmp(helo, "HELO", 4) != 0) {
    FATAL("REPRL: Invalid response from parent");
  }
#endif  // defined(V8_FUZZILLI) || defined(V8_REDLINE)

  {
    Isolate::Scope scope(isolate);
    D8Console* console = cppgc::MakeGarbageCollected<D8Console>(
        isolate->GetCppHeap()->GetAllocationHandle(), isolate);
    Initialize(isolate, console);
    PerIsolateData data(isolate);

    if (i::v8_flags.sandbox_trap_fuzzing) {
#ifdef V8_SANDBOX_TRAP_FUZZER_AVAILABLE
      i::SandboxTrapFuzzer::Enable();
#else
      printf("Trap-based sandbox fuzzing is not available on this platform.");
      base::OS::ExitProcess(1);
#endif
    }

    // Fuzzilli REPRL = read-eval-print-loop
    do {
#ifdef V8_DUMPLING
      v8::internal::Isolate* internal_isolate =
          reinterpret_cast<v8::internal::Isolate*>(isolate);
#endif  // V8_DUMPLING
#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
      if (fuzzilli_reprl) {
        unsigned action = 0;
        ssize_t nread = read(REPRL_CRFD, &action, 4);
        if (nread != 4 || action != 'cexe') {
          FATAL("REPRL: Unknown action: %u", action);
        }
        // With inline-bool-flag coverage, drop the edges hit since the last
        // execution (e.g. during startup) so that they are not attributed to
        // this one. (With trace-pc-guard, such edges are not reported either:
        // their guards are disabled and the parent clears the bitmap before
        // every execution.)
        sanitizer_cov_discard_bool_flags();
      }
#endif  // defined(V8_FUZZILLI) || defined(V8_REDLINE)
#ifdef V8_DUMPLING
      // TODO(mdanylo): ideally this should be a part of fd-based protocol
      // between Fuzzilli and V8.
      if (internal_isolate->dumpling_manager()->IsDumpingEnabled()) {
        internal_isolate->dumpling_manager()->PrepareForNextREPRLCycle();
      }
#endif  // V8_DUMPLING

      result = 0;

      if (options.trace_enabled) {
        platform::tracing::TraceConfig* trace_config;
        if (options.trace_config) {
          std::optional<base::UniqueArray<char>> trace_config_json_str =
              ReadChars(options.trace_config);
          if (!trace_config_json_str) {
            printf("Failed to read trace config from '%s'\n",
                   options.trace_config.get());
            base::OS::ExitProcess(1);
          }
          trace_config = tracing::CreateTraceConfigFromJSON(
              isolate, trace_config_json_str->as_span());
        } else {
          trace_config =
              platform::tracing::TraceConfig::CreateDefaultTraceConfig();
          if (options.enable_system_instrumentation) {
            trace_config->AddIncludedCategory("disabled-by-default-v8.compile");
          }
        }
        tracing_controller->StartTracing(trace_config);
      }

      CpuProfiler* cpu_profiler;
      if (options.cpu_profiler) {
        cpu_profiler = CpuProfiler::New(isolate);
        cpu_profiler->StartProfiling(String::Empty(isolate),
                                     CpuProfilingOptions{});
      }

      if (i::v8_flags.stress_runs > 0) {
        options.stress_runs = i::v8_flags.stress_runs;
        for (int i = 0; i < options.stress_runs; i++) {
          printf("============ Run %d/%d ============\n", i + 1,
                 options.stress_runs.get());
          bool is_last_run = i == options.stress_runs - 1;
          int this_result = RunMain(isolate, is_last_run);
          if (this_result != 0) {
            result = this_result;
            if (!is_last_run) {
              JoinAllWorkerAndIsolateThreads(isolate);
            }
            break;
          }
        }
      } else if (options.code_cache_options != ShellOptions::kNoProduceCache) {
        // Park the main thread here in case the new isolate wants to perform
        // a shared GC to prevent a deadlock.
        reinterpret_cast<i::Isolate*>(isolate)
            ->main_thread_local_isolate()
            ->ExecuteMainThreadWhileParked([&result]() {
              printf("============ Run: Produce code cache ============\n");
              // First run to produce the cache
              Isolate::CreateParams create_params2 =
                  GetDefaultIsolateCreateParams();
              // Use a different hash seed.
              i::v8_flags.hash_seed.Overwrite(i::v8_flags.hash_seed ^ 1337);
              Isolate* isolate2 = Isolate::New(create_params2);
              // Restore old hash seed.
              i::v8_flags.hash_seed.Overwrite(i::v8_flags.hash_seed ^ 1337);
              {
                Isolate::Scope isolate_scope(isolate2);
                D8Console* console2 = cppgc::MakeGarbageCollected<D8Console>(
                    isolate2->GetCppHeap()->GetAllocationHandle(), isolate2);
                Initialize(isolate2, console2);
                PerIsolateData data2(isolate2);

                result = RunMain(isolate2, /*last_run=*/false);
                ResetOnProfileEndListener(isolate2);
              }
              // D8WasmAsyncResolvePromiseTask may be still in the runner at
              // this point. We need to terminate the task runners before the
              // Isolate to avoid retaining stray tasks with v8::Global pointing
              // into a reclaimed Isolate.
              platform::NotifyIsolateShutdown(g_default_platform, isolate2);
              isolate2->Dispose();
            });

        // Change the options to consume cache
        DCHECK(options.compile_options == v8::ScriptCompiler::kEagerCompile ||
               options.compile_options ==
                   v8::ScriptCompiler::kNoCompileOptions);
        options.compile_options.Overwrite(
            v8::ScriptCompiler::kConsumeCodeCache);
        options.code_cache_options.Overwrite(ShellOptions::kNoProduceCache);

        printf("============ Run: Consume code cache ============\n");
        // Second run to consume the cache in current isolate
        result = RunMain(isolate, /*last_run=*/true);
        options.compile_options.Overwrite(
            v8::ScriptCompiler::kNoCompileOptions);
      } else if (options.bundle_reprl && !fuzzilli_reprl) {
        result = RunBundleReprl(isolate);
      } else {
        result = RunMain(isolate, /*last_run=*/true);
#ifdef V8_ENABLE_EXPERIMENTAL_MOCK_DOM
        if (options.mock_dom && mock_dom::UncaughtErrorCount() > 0) {
          printf("%d uncaught error(s) in --experimental-mock-dom page code.\n",
                 mock_dom::UncaughtErrorCount());
          result = 1;
        }
#endif  // V8_ENABLE_EXPERIMENTAL_MOCK_DOM
      }

      // Run interactive shell if explicitly requested or if no script has been
      // executed, but never on --test
      if (use_interactive_shell()) {
        RunShell(isolate);
      }

      if (options.cpu_profiler) {
        CpuProfile* profile =
            cpu_profiler->StopProfiling(String::Empty(isolate));
        if (options.cpu_profiler_print) {
          const internal::ProfileNode* root =
              reinterpret_cast<const internal::ProfileNode*>(
                  profile->GetTopDownRoot());
          root->Print(0);
        }
        profile->Delete();
        cpu_profiler->Dispose();
      }

#ifdef V8_DUMPLING
      // Need to make sure that dump file is fully readable by Fuzzilli.
      // TODO(mdanylo): ideally this should be a part of fd-based protocol
      // between Fuzzilli and V8.
      if (internal_isolate->dumpling_manager()->IsDumpingEnabled()) {
        internal_isolate->dumpling_manager()->FinishCurrentREPRLCycle();
      }
#endif  // V8_DUMPLING

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
      if (Shell::fuzzilli_reprl_failed_) {
        result = 1;
        Shell::fuzzilli_reprl_failed_ = false;
      }
      // Send result to parent (fuzzilli) and reset edge guards.
      if (fuzzilli_reprl) {
        // Reset isolate state and join leftover background jobs before flushing
        // coverage, flushing output, notifying the parent, and re-arming edge
        // guards.
        ResetIsolateStateForReprl(isolate);

        int status = result << 8;

        size_t num_optimized_code_edges = 0;
        if (i::v8_flags.fuzzilli_enable_optimized_code_coverage) {
          num_optimized_code_edges =
              cov_update_and_reset_optimized_code_coverage();
        }

        // With inline-bool-flag coverage, the edges are only written to the
        // shared memory bitmap here (or when crashing), so this must happen
        // before the bitmap is read, i.e. before the coverage statistics are
        // computed and before the parent is notified.
        sanitizer_cov_flush_bool_flags();
        if (options.fuzzilli_coverage_statistics) {
          std::vector<bool> bitmap =
              i::BasicBlockProfiler::Get()->GetCoverageBitmap(
                  reinterpret_cast<i::Isolate*>(isolate));
          int tot = 0;
          for (bool b : bitmap) {
            if (b) tot++;
          }
          static int iteration_counter = 0;
          std::ofstream covlog("covlog.txt", std::ios::app);
          covlog << iteration_counter << "\t" << tot << "\t"
                 << sanitizer_cov_count_discovered_edges() << "\t"
                 << bitmap.size() << "\t" << num_optimized_code_edges
                 << std::endl;
          iteration_counter++;
        }
        // This is run once per REPRL loop. In case of crash the coverage of
        // crash will not be stored in shared memory. Therefore, it would be
        // useful, if we could store these coverage information into shared
        // memory in real time.
        if (options.fuzzilli_enable_builtins_coverage &&
            cov_has_builtins_edges()) {
          i::BasicBlockProfiler::Get()->ForEachExecutedBlockAndReset(
              reinterpret_cast<i::Isolate*>(isolate), cov_set_builtin_edge);
        }
        // In REPRL mode, stdout and stderr can be regular files, so they need
        // to be flushed after every execution
        fflush(stdout);
        fflush(stderr);
        CHECK_EQ(write(REPRL_CWFD, &status, 4), 4);
        sanitizer_cov_reset_edgeguards();
      }
#endif  // defined(V8_FUZZILLI) || defined(V8_REDLINE)
    } while (fuzzilli_reprl);

    // Shut down contexts and collect garbage.
    cached_code_map_.clear();
    evaluation_context_.Reset();
    stringify_function_.Reset();
    ResetOnProfileEndListener(isolate);
    CollectGarbage(isolate);
  }
  OnExit(isolate, true);

  // Delete the platform explicitly here to write the tracing output to the
  // tracing file.
  if (options.trace_enabled) {
    tracing_controller->StopTracing();
  }
  g_default_platform = nullptr;
  g_platform.reset();

#ifdef V8_TARGET_OS_WIN
  Shell::FreeUnicodeFilenameArgs();
#endif

  Shell::array_buffer_allocator = nullptr;

  return result;
}

}  // namespace v8

int main(int argc, char* argv[]) { return v8::Shell::Main(argc, argv); }

#undef CHECK
#undef DCHECK
