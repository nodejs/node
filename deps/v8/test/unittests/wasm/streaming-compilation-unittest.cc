// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>

#include "include/libplatform/libplatform.h"
#include "include/v8-initialization.h"
#include "include/v8-profiler.h"
#include "src/api/api-inl.h"
#include "src/base/vector.h"
#include "src/handles/global-handles-inl.h"
#include "src/init/v8.h"
#include "src/objects/managed.h"
#include "src/objects/objects-inl.h"
#include "src/wasm/module-compiler.h"
#include "src/wasm/module-decoder.h"
#include "src/wasm/streaming-decoder.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-module-builder.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-objects.h"
#include "src/wasm/wasm-serialization.h"
#include "test/common/wasm/flag-utils.h"
#include "test/common/wasm/test-signatures.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/common/wasm/wasm-module-runner.h"
#include "test/unittests/wasm/wasm-runner.h"

namespace v8::internal::wasm {

namespace {

class MockPlatform final : public v8::Platform {
 public:
  explicit MockPlatform(v8::Platform* default_platform)
      : default_platform_(default_platform),
        task_runner_(std::make_shared<MockTaskRunner>()) {
    CHECK_NOT_NULL(default_platform_);
    i::V8::SetPlatformForTesting(this);
  }

  ~MockPlatform() override {
    for (auto* job_handle : job_handles_) job_handle->ResetPlatform();
    if (i::V8::GetCurrentPlatform() == this) {
      i::V8::SetPlatformForTesting(default_platform_);
    }
  }

  v8::PageAllocator* GetPageAllocator() override {
    return default_platform_->GetPageAllocator();
  }

  void OnCriticalMemoryPressure() override {
    default_platform_->OnCriticalMemoryPressure();
  }

  int NumberOfWorkerThreads() override {
    return default_platform_->NumberOfWorkerThreads();
  }

  std::unique_ptr<v8::JobHandle> CreateJobImpl(
      v8::TaskPriority priority, std::unique_ptr<v8::JobTask> job_task,
      const v8::SourceLocation& location) override {
    auto orig_job_handle = v8::platform::NewDefaultJobHandle(
        this, priority, std::move(job_task), 1);
    auto job_handle =
        std::make_unique<MockJobHandle>(std::move(orig_job_handle), this);
    job_handles_.insert(job_handle.get());
    return job_handle;
  }

  std::shared_ptr<TaskRunner> GetForegroundTaskRunner(
      v8::Isolate* isolate, v8::TaskPriority) override {
    return task_runner_;
  }

  void PostTaskOnWorkerThreadImpl(v8::TaskPriority priority,
                                  std::unique_ptr<v8::Task> task,
                                  const v8::SourceLocation& location) override {
    task_runner_->PostTask(std::move(task));
  }

  void PostDelayedTaskOnWorkerThreadImpl(
      v8::TaskPriority priority, std::unique_ptr<v8::Task> task,
      double delay_in_seconds, const v8::SourceLocation& location) override {
    task_runner_->PostDelayedTask(std::move(task), delay_in_seconds);
  }

  double MonotonicallyIncreasingTime() override {
    return default_platform_->MonotonicallyIncreasingTime();
  }

  double CurrentClockTimeMillis() override {
    return default_platform_->CurrentClockTimeMillis();
  }

  bool IdleTasksEnabled(v8::Isolate* isolate) override { return false; }

  v8::TracingController* GetTracingController() override {
    return default_platform_->GetTracingController();
  }

  v8::ThreadIsolatedAllocator* GetThreadIsolatedAllocator() override {
    return default_platform_->GetThreadIsolatedAllocator();
  }

  void ExecuteTasks() { task_runner_->ExecuteTasks(); }
  void ExecuteNestedTasks() { task_runner_->ExecuteNestedTasks(); }

  size_t NumValidJobHandles() const {
    return std::count_if(
        job_handles_.begin(), job_handles_.end(),
        [](MockJobHandle* handle) { return handle->IsValid(); });
  }

 private:
  class MockTaskRunner final : public TaskRunner {
   public:
    void PostTaskImpl(std::unique_ptr<v8::Task> task,
                      const SourceLocation& location) override {
      base::MutexGuard lock_scope(&tasks_lock_);
      tasks_.push(std::move(task));
    }

    void PostNonNestableTaskImpl(std::unique_ptr<Task> task,
                                 const SourceLocation& location) override {
      base::MutexGuard lock_scope(&tasks_lock_);
      non_nestable_tasks_.push(std::move(task));
    }

    void PostDelayedTaskImpl(std::unique_ptr<Task> task,
                             double delay_in_seconds,
                             const SourceLocation& location) override {
      base::MutexGuard lock_scope(&tasks_lock_);
      delayed_tasks_.emplace_back(
          std::move(task), base::TimeTicks::Now() +
                               base::TimeDelta::FromSecondsD(delay_in_seconds));
    }

    void PostNonNestableDelayedTaskImpl(
        std::unique_ptr<Task> task, double delay_in_seconds,
        const SourceLocation& location) override {
      PostDelayedTask(std::move(task), delay_in_seconds);
    }

    void PostIdleTaskImpl(std::unique_ptr<IdleTask> task,
                          const SourceLocation& location) override {
      UNREACHABLE();
    }

    bool IdleTasksEnabled() override { return false; }
    bool NonNestableTasksEnabled() const override { return true; }
    bool NonNestableDelayedTasksEnabled() const override { return true; }

    // The test must call this repeatedly if delayed tasks were posted, until
    // all such tasks have been executed.
    void ExecuteTasks() { ExecuteTasksImpl(/* include_non_nestable */ true); }

    void ExecuteNestedTasks() {
      ExecuteTasksImpl(/* include_non_nestable */ false);
    }

   private:
    void ExecuteTasksImpl(bool include_non_nestable) {
      std::queue<std::unique_ptr<v8::Task>> tasks;
      while (true) {
        {
          base::MutexGuard lock_scope(&tasks_lock_);
          tasks.swap(tasks_);
          if (include_non_nestable) {
            while (!non_nestable_tasks_.empty()) {
              tasks.push(std::move(non_nestable_tasks_.front()));
              non_nestable_tasks_.pop();
            }
          }
          // Move all delayed tasks which are ready for execution to {tasks_}.
          base::TimeTicks now = base::TimeTicks::Now();
          for (auto it = delayed_tasks_.begin(), end = delayed_tasks_.end();
               it != end;) {
            if (it->second > now) {
              ++it;
              continue;
            }
            tasks.push(std::move(it->first));
            it = delayed_tasks_.erase(it);
          }
        }
        // Stop if there are no tasks to execute. Otherwise execute the tasks,
        // then check again.
        if (tasks.empty()) break;
        while (!tasks.empty()) {
          std::unique_ptr<Task> task = std::move(tasks.front());
          tasks.pop();
          task->Run();
        }
      }
    }

    base::Mutex tasks_lock_;
    // We do not execute tasks concurrently, so we only need one list of tasks.
    std::queue<std::unique_ptr<v8::Task>> tasks_;
    std::queue<std::unique_ptr<v8::Task>> non_nestable_tasks_;
    std::list<std::pair<std::unique_ptr<v8::Task>, base::TimeTicks>>
        delayed_tasks_;
  };

  class MockJobHandle : public JobHandle {
   public:
    explicit MockJobHandle(std::unique_ptr<JobHandle> orig_handle,
                           MockPlatform* platform)
        : orig_handle_(std::move(orig_handle)), platform_(platform) {}

    ~MockJobHandle() {
      if (platform_) platform_->job_handles_.erase(this);
    }

    void ResetPlatform() { platform_ = nullptr; }

    void NotifyConcurrencyIncrease() override {
      orig_handle_->NotifyConcurrencyIncrease();
    }
    void Join() override { orig_handle_->Join(); }
    void Cancel() override { orig_handle_->Cancel(); }
    void CancelAndDetach() override { orig_handle_->CancelAndDetach(); }
    bool IsActive() override { return orig_handle_->IsActive(); }
    bool IsValid() override { return orig_handle_->IsValid(); }

   private:
    std::unique_ptr<JobHandle> orig_handle_;
    MockPlatform* platform_;
  };

  v8::Platform* default_platform_;
  FlagScope<bool> no_stress_concurrent_allocation_{
      &v8_flags.stress_concurrent_allocation, false};
  std::shared_ptr<MockTaskRunner> task_runner_;
  std::unordered_set<MockJobHandle*> job_handles_;
};

enum class CompilationState {
  kPending,
  kFinished,
  kFailed,
};

class TestResolver : public CompilationResultResolver {
 public:
  TestResolver(i::Isolate* isolate, CompilationState* state,
               std::string* error_message,
               IndirectHandle<WasmModuleObject>* module_object)
      : isolate_(isolate),
        state_(state),
        error_message_(error_message),
        module_object_(module_object) {}

  void OnCompilationSucceeded(
      i::DirectHandle<i::WasmModuleObject> module) override {
    *state_ = CompilationState::kFinished;
    *module_object_ = isolate_->global_handles()->Create(*module);
  }

  void OnCompilationFailed(i::DirectHandle<i::JSAny> error_reason) override {
    *state_ = CompilationState::kFailed;
    DirectHandle<String> str =
        Object::ToString(isolate_, error_reason).ToHandleChecked();
    error_message_->assign(str->ToCString().get());
    // Print the error message, for easier debugging on tests that unexpectedly
    // fail compilation.
    PrintF("Compilation failed: %s\n", error_message_->c_str());
  }

 private:
  i::Isolate* isolate_;
  CompilationState* const state_;
  std::string* const error_message_;
  IndirectHandle<WasmModuleObject>* const module_object_;
};

class StreamTester {
 public:
  explicit StreamTester(v8::Isolate* isolate)
      : zone_(&allocator_, "StreamTester") {
    Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);

    WasmEnabledFeatures features = WasmEnabledFeatures::FromIsolate(i_isolate);
    stream_ = GetWasmEngine()->StartStreamingCompilation(
        features, CompileTimeImports{}, "WebAssembly.compileStreaming()",
        std::make_shared<TestResolver>(i_isolate, &state_, &error_message_,
                                       &module_object_));
    stream_->InitializeIsolateSpecificInfo(i_isolate);
  }

  std::shared_ptr<StreamingDecoder> stream() const { return stream_; }

  // Compiled module object, valid after successful compile.
  DirectHandle<WasmModuleObject> module_object() const {
    CHECK(!module_object_.is_null());
    return module_object_;
  }

  // Compiled native module, valid after successful compile.
  CppGCManaged<NativeModule>::Ptr native_module() const {
    return module_object()->native_module();
  }

  // Run all compiler tasks, both foreground and background tasks.
  void RunCompilerTasks() {
    static_cast<MockPlatform*>(i::V8::GetCurrentPlatform())->ExecuteTasks();
  }

  bool IsPromiseFulfilled() { return state_ == CompilationState::kFinished; }

  bool IsPromiseRejected() { return state_ == CompilationState::kFailed; }

  bool IsPromisePending() { return state_ == CompilationState::kPending; }

  void OnBytesReceived(const uint8_t* start, size_t length) {
    stream_->OnBytesReceived(base::Vector<const uint8_t>(start, length));
  }

  void FinishStream() { stream_->Finish({}); }

  void FinishStreamWithCachedModuleBytes(
      base::Vector<const uint8_t> cached_bytes) {
    stream_->Finish(
        [cached_bytes](
            WasmStreaming::ModuleCachingInterface& caching_interface) {
          caching_interface.SetCachedCompiledModuleBytes(cached_bytes);
        });
  }

  void SetHasCompiledModuleBytes() { stream_->SetHasCompiledModuleBytes(); }

  Zone* zone() { return &zone_; }

  const std::string& error_message() const { return error_message_; }

 private:
  AccountingAllocator allocator_;
  Zone zone_;
  CompilationState state_ = CompilationState::kPending;
  std::string error_message_;
  // This is always a global handle.
  IndirectHandle<WasmModuleObject> module_object_;
  std::shared_ptr<StreamingDecoder> stream_;
};

template <typename TMixin>
class WithMockPlatformMixin : public TMixin {
 public:
  WithMockPlatformMixin() : mock_platform_(this->platform()) {}
  WithMockPlatformMixin(const WithMockPlatformMixin&) = delete;
  WithMockPlatformMixin& operator=(const WithMockPlatformMixin&) = delete;

  void TearDown() override {
    // Restore default_platform_ before ~IsolateWrapper() calls
    // v8::platform::PumpMessageLoop.
    if (i::V8::GetCurrentPlatform() == &mock_platform_) {
      i::V8::SetPlatformForTesting(this->platform());
    }
    TMixin::TearDown();
  }

  MockPlatform& mock_platform() { return mock_platform_; }

 private:
  MockPlatform mock_platform_;
};

}  // namespace

using StreamingCompilationTest = WithIsolateScopeMixin<WithIsolateMixin<
    WithMockPlatformMixin<WithWasmTrapHandlerMixin<TestWithPlatform>>>>;

#define RUN_STREAM(name)                                                     \
  v8::Isolate* isolate = v8_isolate();                                       \
  v8::HandleScope handle_scope(isolate);                                     \
  v8::Local<v8::Context> context = v8::Context::New(isolate);                \
  v8::Context::Scope context_scope(context);                                 \
  /* Reduce tiering budget so we do not need to execute too long. */         \
  i::FlagScope<int> reduced_tiering_budget(&i::v8_flags.wasm_tiering_budget, \
                                           1);                               \
  RunStream_##name(&mock_platform(), isolate);

#define STREAM_TEST(name)                                                  \
  void RunStream_##name(MockPlatform*, v8::Isolate*);                      \
  TEST_F(StreamingCompilationTest, Async##name) {                          \
    RUN_STREAM(name);                                                      \
  }                                                                        \
                                                                           \
  TEST_F(StreamingCompilationTest, SingleThreaded##name) {                 \
    i::FlagScope<bool> single_threaded_scope(&i::v8_flags.single_threaded, \
                                             true);                        \
    RUN_STREAM(name);                                                      \
  }                                                                        \
  void RunStream_##name(MockPlatform* platform, v8::Isolate* isolate)

constexpr const char* kExportNames[] = {"a", "b", "c"};

// Create a valid module with 3 functions.
ZoneBuffer GetValidModuleBytes(Zone* zone) {
  ZoneBuffer buffer(zone);
  WasmModuleBuilder builder(zone);
  uint8_t i = 0;
  for (const char* export_name : kExportNames) {
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::i_iii());
    f->EmitCode({kExprLocalGet, i, kExprEnd});
    CHECK_GE(3, ++i);
    builder.AddExport(export_name, f);
  }
  builder.WriteTo(&buffer);
  return buffer;
}

// Create the same valid module as above and serialize it to test streaming
// with compiled module caching.
ZoneBuffer GetValidCompiledModuleBytes(v8::Isolate* isolate, Zone* zone,
                                       ZoneBuffer wire_bytes) {
  // Use a tester to compile to a NativeModule.
  StreamTester tester(isolate);
  tester.OnBytesReceived(wire_bytes.begin(), wire_bytes.size());
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());

  CppGCManaged<NativeModule>::Ptr native_module = tester.native_module();
  CHECK_NOT_NULL(native_module);

  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  std::vector<IndirectHandle<WasmExportedFunction>> exported_functions;
  {
    ErrorThrower thrower{i_isolate, "GetValidCompiledModuleBytes"};
    DirectHandle<WasmInstanceObject> instance =
        GetWasmEngine()
            ->SyncInstantiate(i_isolate, &thrower, tester.module_object(), {})
            .ToHandleChecked();
    CHECK(!thrower.error());

    // Call the exported functions repeatedly until they are all tiered up.
    for (const char* export_name : kExportNames) {
      exported_functions.push_back(indirect_handle(
          testing::GetExportedFunction(i_isolate, instance, export_name)
              .ToHandleChecked(),
          i_isolate));
    }
  }
  while (true) {
    WasmCodeRefScope code_ref_scope;
    std::vector<WasmCode*> all_code = native_module->SnapshotCodeTable().first;
    if (std::all_of(all_code.begin(), all_code.end(), [](const WasmCode* code) {
          return code && code->tier() == ExecutionTier::kTurbofan;
        })) {
      break;
    }
    for (DirectHandle<WasmExportedFunction> exported_function :
         exported_functions) {
      DirectHandle<Object> return_value =
          Execution::Call(i_isolate, exported_function,
                          i_isolate->factory()->undefined_value(), {})
              .ToHandleChecked();
      CHECK(IsSmi(*return_value));
      CHECK_EQ(0, Cast<Smi>(*return_value).value());
    }
    tester.RunCompilerTasks();
  }

  // Serialize the NativeModule.
  i::wasm::WasmSerializer serializer(native_module.raw());
  size_t size = serializer.GetSerializedNativeModuleSize();
  std::vector<uint8_t> buffer(size);
  CHECK(serializer.SerializeNativeModule(base::VectorOf(buffer)));
  ZoneBuffer result(zone, size);
  result.write(buffer.data(), size);
  return result;
}

// Test that all bytes arrive before doing any compilation. FinishStream is
// called immediately.
STREAM_TEST(TestAllBytesArriveImmediatelyStreamFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetValidModuleBytes(tester.zone());

  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.FinishStream();

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseFulfilled());
}

// Test that all bytes arrive before doing any compilation. FinishStream is
// called after the compilation is done.
STREAM_TEST(TestAllBytesArriveAOTCompilerFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetValidModuleBytes(tester.zone());

  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());

  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseFulfilled());
}

size_t GetFunctionOffset(i::Isolate* isolate, base::Vector<const uint8_t> bytes,
                         size_t index) {
  WasmDetectedFeatures unused_detected_features;
  ModuleResult result = DecodeWasmModule(WasmEnabledFeatures::All(), bytes,
                                         false, &unused_detected_features);
  CHECK(result.ok());
  const WasmFunction* func = &result.value()->functions[index];
  return func->code.offset();
}

// Test that some functions come in the beginning, some come after some
// functions already got compiled.
STREAM_TEST(TestCutAfterOneFunctionStreamFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetValidModuleBytes(tester.zone());

  Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  size_t offset = GetFunctionOffset(i_isolate, base::VectorOf(buffer), 1);
  tester.OnBytesReceived(buffer.begin(), offset);
  tester.RunCompilerTasks();
  CHECK(tester.IsPromisePending());
  tester.OnBytesReceived(buffer.begin() + offset, buffer.size() - offset);
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
}

// Test that some functions come in the beginning, some come after some
// functions already got compiled. Call FinishStream after the compilation is
// done.
STREAM_TEST(TestCutAfterOneFunctionCompilerFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetValidModuleBytes(tester.zone());

  Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  size_t offset = GetFunctionOffset(i_isolate, base::VectorOf(buffer), 1);
  tester.OnBytesReceived(buffer.begin(), offset);
  tester.RunCompilerTasks();
  CHECK(tester.IsPromisePending());
  tester.OnBytesReceived(buffer.begin() + offset, buffer.size() - offset);
  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
}

// Create a module with an invalid global section.
ZoneBuffer GetModuleWithInvalidSection(Zone* zone) {
  ZoneBuffer buffer(zone);
  WasmModuleBuilder builder(zone);
  // Add an invalid global to the module. The decoder will fail there.
  builder.AddGlobal(kWasmVoid, true, WasmInitExpr::GlobalGet(12));
  {
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::i_iii());
    f->EmitCode({kExprLocalGet, 0, kExprEnd});
  }
  {
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::i_iii());
    f->EmitCode({kExprLocalGet, 1, kExprEnd});
  }
  {
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::i_iii());
    f->EmitCode({kExprLocalGet, 2, kExprEnd});
  }
  builder.WriteTo(&buffer);
  return buffer;
}

// Test an error in a section, found by the ModuleDecoder.
STREAM_TEST(TestErrorInSectionStreamFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetModuleWithInvalidSection(tester.zone());

  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.FinishStream();

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

STREAM_TEST(TestErrorInSectionCompilerFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetModuleWithInvalidSection(tester.zone());

  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

STREAM_TEST(TestErrorInSectionWithCuts) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetModuleWithInvalidSection(tester.zone());

  const uint8_t* current = buffer.begin();
  size_t remaining = buffer.end() - buffer.begin();
  while (current < buffer.end()) {
    size_t size = std::min(remaining, size_t{10});
    tester.OnBytesReceived(current, size);
    tester.RunCompilerTasks();
    current += 10;
    remaining -= size;
  }
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

ZoneBuffer GetModuleWithInvalidSectionSize(Zone* zone) {
  // We get a valid module and overwrite the size of the first section with an
  // invalid value.
  ZoneBuffer buffer = GetValidModuleBytes(zone);
  // 9 == 4 (wasm magic) + 4 (version) + 1 (section code)
  uint8_t* section_size_address = const_cast<uint8_t*>(buffer.begin()) + 9;
  // 0x808080800F is an invalid module size in leb encoding.
  section_size_address[0] = 0x80;
  section_size_address[1] = 0x80;
  section_size_address[2] = 0x80;
  section_size_address[3] = 0x80;
  section_size_address[4] = 0x0F;
  return buffer;
}

STREAM_TEST(TestErrorInSectionSizeStreamFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetModuleWithInvalidSectionSize(tester.zone());
  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

STREAM_TEST(TestErrorInSectionSizeCompilerFinishesFirst) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetModuleWithInvalidSectionSize(tester.zone());
  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

STREAM_TEST(TestErrorInSectionSizeWithCuts) {
  StreamTester tester(isolate);
  ZoneBuffer buffer = GetModuleWithInvalidSectionSize(tester.zone());
  const uint8_t* current = buffer.begin();
  size_t remaining = buffer.end() - buffer.begin();
  while (current < buffer.end()) {
    size_t size = std::min(remaining, size_t{10});
    tester.OnBytesReceived(current, size);
    tester.RunCompilerTasks();
    current += 10;
    remaining -= size;
  }
  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

// Test an error in the code section, found by the ModuleDecoder. The error is a
// functions count in the code section which differs from the functions count in
// the function section.
STREAM_TEST(TestErrorInCodeSectionDetectedByModuleDecoder) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // body size
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 2),    // section size
      U32V_1(2),                          // !!! invalid function count !!!
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.FinishStream();

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

STREAM_TEST(TestSectionOrderErrorWithEmptyCodeSection) {
  // Valid: Export, then Code.
  const uint8_t valid[] = {WASM_MODULE_HEADER, SECTION(Export, ENTRY_COUNT(0)),
                           SECTION(Code, ENTRY_COUNT(0))};
  // Invalid: Code, then Export.
  const uint8_t invalid[] = {WASM_MODULE_HEADER, SECTION(Code, ENTRY_COUNT(0)),
                             SECTION(Export, ENTRY_COUNT(0))};

  StreamTester tester_valid(isolate);
  tester_valid.OnBytesReceived(valid, arraysize(valid));
  tester_valid.FinishStream();
  tester_valid.RunCompilerTasks();
  CHECK(tester_valid.IsPromiseFulfilled());

  StreamTester tester_invalid(isolate);
  tester_invalid.OnBytesReceived(invalid, arraysize(invalid));
  tester_invalid.FinishStream();
  tester_invalid.RunCompilerTasks();
  CHECK(tester_invalid.IsPromiseRejected());
  CHECK_NE(std::string::npos,
           tester_invalid.error_message().find("unexpected section <Export>"));
}

STREAM_TEST(TestSectionOrderErrorWithNonEmptyCodeSection) {
  // Valid: Export, then Code.
  const uint8_t valid[] = {
      WASM_MODULE_HEADER, SECTION(Type, ENTRY_COUNT(1), SIG_ENTRY_v_v),
      SECTION(Function, ENTRY_COUNT(1), SIG_INDEX(0)),
      SECTION(Export, ENTRY_COUNT(0)),
      SECTION(Code, ENTRY_COUNT(1), ADD_COUNT(WASM_NO_LOCALS, kExprEnd))};
  // Invalid: Code, then Export.
  const uint8_t invalid[] = {
      WASM_MODULE_HEADER, SECTION(Type, ENTRY_COUNT(1), SIG_ENTRY_v_v),
      SECTION(Function, ENTRY_COUNT(1), SIG_INDEX(0)),
      SECTION(Code, ENTRY_COUNT(1), ADD_COUNT(WASM_NO_LOCALS, kExprEnd)),
      SECTION(Export, ENTRY_COUNT(0))};

  StreamTester tester_valid(isolate);
  tester_valid.OnBytesReceived(valid, arraysize(valid));
  tester_valid.FinishStream();
  tester_valid.RunCompilerTasks();
  CHECK(tester_valid.IsPromiseFulfilled());

  StreamTester tester_invalid(isolate);
  tester_invalid.OnBytesReceived(invalid, arraysize(invalid));
  tester_invalid.FinishStream();
  tester_invalid.RunCompilerTasks();
  CHECK(tester_invalid.IsPromiseRejected());
  CHECK_NE(std::string::npos,
           tester_invalid.error_message().find("unexpected section <Export>"));
}

// Test an error in the code section, found by the StreamingDecoder. The error
// is an invalid function body size, so that there are not enough bytes in the
// code section for the function body.
STREAM_TEST(TestErrorInCodeSectionDetectedByStreamingDecoder) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(26),                 // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 3),    // section size
      U32V_1(3),                          // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.FinishStream();

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

// Test an error in the code section, found by the Compiler. The error is an
// invalid return type.
STREAM_TEST(TestErrorInCodeSectionDetectedByCompiler) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  uint8_t invalid_code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprI64Const, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 2 +
             arraysize(invalid_code)),  // section size
      U32V_1(3),                        // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.RunCompilerTasks();
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.OnBytesReceived(invalid_code, arraysize(invalid_code));
  tester.RunCompilerTasks();
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

// Test Abort before any bytes arrive.
STREAM_TEST(TestAbortImmediately) {
  StreamTester tester(isolate);
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort within a section.
STREAM_TEST(TestAbortWithinSection1) {
  StreamTester tester(isolate);
  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                // module header
      kTypeSectionCode,                  // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),  // section size
      U32V_1(1)                          // type count
                                         // Type section is not yet complete.
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort within a section.
STREAM_TEST(TestAbortWithinSection2) {
  StreamTester tester(isolate);
  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      // Function section is not yet complete.
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort just before the code section.
STREAM_TEST(TestAbortAfterSection) {
  StreamTester tester(isolate);
  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort after the function count in the code section. The compiler tasks
// execute before the abort.
STREAM_TEST(TestAbortAfterFunctionsCount1) {
  StreamTester tester(isolate);
  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(20),                         // section size
      U32V_1(3),                          // functions count
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort after the function count in the code section. The compiler tasks
// do not execute before the abort.
STREAM_TEST(TestAbortAfterFunctionsCount2) {
  StreamTester tester(isolate);
  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(20),                         // section size
      U32V_1(3),                          // functions count
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort after some functions got compiled. The compiler tasks execute
// before the abort.
STREAM_TEST(TestAbortAfterFunctionGotCompiled1) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(20),                         // section size
      U32V_1(3),                          // functions count
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort after some functions got compiled. The compiler tasks execute
// before the abort.
STREAM_TEST(TestAbortAfterFunctionGotCompiled2) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(20),                         // section size
      U32V_1(3),                          // functions count
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort after all functions got compiled.
STREAM_TEST(TestAbortAfterCodeSection1) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // body size
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 3),    // section size
      U32V_1(3),                          // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

// Test Abort after all functions got compiled.
STREAM_TEST(TestAbortAfterCodeSection2) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // body size
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 3),    // section size
      U32V_1(3),                          // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

STREAM_TEST(TestAbortAfterCompilationError1) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  uint8_t invalid_code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprI64Const, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 2 +
             arraysize(invalid_code)),  // section size
      U32V_1(3),                        // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(invalid_code, arraysize(invalid_code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

STREAM_TEST(TestAbortAfterCompilationError2) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  uint8_t invalid_code[] = {
      U32V_1(4),                  // !!! invalid body size !!!
      U32V_1(0),                  // locals count
      kExprI64Const, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 2 +
             arraysize(invalid_code)),  // section size
      U32V_1(3),                        // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(invalid_code, arraysize(invalid_code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.stream()->Abort();
  tester.RunCompilerTasks();
}

STREAM_TEST(TestOnlyModuleHeader) {
  StreamTester tester(isolate);

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,  // module header
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.FinishStream();
  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseFulfilled());
}

STREAM_TEST(TestModuleWithZeroFunctions) {
  StreamTester tester(isolate);

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,    // module header
      kTypeSectionCode,      // section code
      U32V_1(1),             // section size
      U32V_1(0),             // type count
      kFunctionSectionCode,  // section code
      U32V_1(1),             // section size
      U32V_1(0),             // functions count
      kCodeSectionCode,      // section code
      U32V_1(1),             // section size
      U32V_1(0),             // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
}

STREAM_TEST(TestModuleWithMultipleFunctions) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // body size
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 3),    // section size
      U32V_1(3),                          // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.OnBytesReceived(code, arraysize(code));
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
}

STREAM_TEST(TestModuleWithDataSection) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(4),                  // body size
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(1 + arraysize(code) * 3),    // section size
      U32V_1(3),                          // functions count
  };

  const uint8_t data_section[] = {
      kDataSectionCode,  // section code
      U32V_1(1),         // section size
      U32V_1(0),         // data segment count
  };
  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.RunCompilerTasks();
  tester.OnBytesReceived(data_section, arraysize(data_section));
  tester.RunCompilerTasks();
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
}
// Test that all bytes arrive before doing any compilation. FinishStream is
// called immediately.
STREAM_TEST(TestModuleWithImportedFunction) {
  StreamTester tester(isolate);
  ZoneBuffer buffer(tester.zone());
  WasmModuleBuilder builder(tester.zone());
  builder.AddImport("Test", TestSignatures::i_iii());
  {
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::i_iii());
    f->EmitCode({kExprLocalGet, 0, kExprEnd});
  }
  builder.WriteTo(&buffer);

  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.FinishStream();

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseFulfilled());
}

STREAM_TEST(TestIncrementalCaching) {
  FLAG_VALUE_SCOPE(wasm_tier_up, false);
  constexpr int threshold = 10;  // 10 bytes
  FlagScope<int> caching_threshold(&v8_flags.wasm_caching_threshold, threshold);
  FlagScope<int> caching_hard_threshold(&v8_flags.wasm_caching_hard_threshold,
                                        threshold);
  StreamTester tester(isolate);
  int call_cache_counter = 0;
  tester.stream()->SetMoreFunctionsCanBeSerializedCallback(
      [&call_cache_counter](
          const std::shared_ptr<i::wasm::NativeModule>& native_module) {
        call_cache_counter++;
      });

  ZoneBuffer buffer(tester.zone());
  WasmModuleBuilder builder(tester.zone());
  builder.AddMemory(1);

  std::string_view function_names[] = {"f0", "f1", "f2"};
  for (int i = 0; i < 3; ++i) {
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::v_v());

    constexpr int64_t val = 0x123456789abc;
    constexpr int index = 0x1234;
    uint8_t store_mem[] = {
        WASM_STORE_MEM(MachineType::Int64(), WASM_I32V(index), WASM_I64V(val))};
    constexpr uint32_t kStoreLength = 20;
    CHECK_EQ(kStoreLength, arraysize(store_mem));

    // Produce a store {threshold} many times to reach the caching threshold.
    constexpr uint32_t kCodeLength = kStoreLength * threshold + 1;
    uint8_t code[kCodeLength];
    for (int j = 0; j < threshold; ++j) {
      memcpy(code + (j * kStoreLength), store_mem, kStoreLength);
    }
    code[kCodeLength - 1] = WasmOpcode::kExprEnd;
    f->EmitCode(code, kCodeLength);
    builder.AddExport(function_names[i], f);
  }
  builder.WriteTo(&buffer);
  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
  tester.native_module();
  constexpr std::string_view kNoSourceUrl{"", 0};
  Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  IndirectHandle<WasmInstanceObject> instance;
  {
    DirectHandle<Script> script = GetWasmEngine()->GetOrCreateScript(
        i_isolate, tester.native_module().as_shared_ptr(), kNoSourceUrl);
    DirectHandle<WasmModuleObject> module_object =
        WasmModuleObject::New(i_isolate, script);
    ErrorThrower thrower(i_isolate, "Instantiation");
    // We instantiated before, so the second instantiation must also succeed:
    instance = indirect_handle(
        GetWasmEngine()
            ->SyncInstantiate(i_isolate, &thrower, module_object, {})
            .ToHandleChecked(),
        i_isolate);
    CHECK(!thrower.error());

    WasmCodeRefScope code_scope;
    CppGCManaged<NativeModule>::Ptr module = tester.native_module();
    CHECK(module->GetCode(0) == nullptr || module->GetCode(0)->is_liftoff());
    CHECK(module->GetCode(1) == nullptr || module->GetCode(1)->is_liftoff());
    CHECK(module->GetCode(2) == nullptr || module->GetCode(2)->is_liftoff());
    // No TurboFan compilation happened yet, and therefore no call to the cache.
    CHECK_EQ(0, call_cache_counter);
    i::wasm::TriggerTierUp(i_isolate, instance->trusted_data(i_isolate), 0);
  }
  tester.RunCompilerTasks();
  size_t serialized_size;
  {
    WasmCodeRefScope code_scope;
    CppGCManaged<NativeModule>::Ptr module = tester.native_module();
    CHECK(!module->GetCode(0)->is_liftoff());
    CHECK(module->GetCode(1) == nullptr || module->GetCode(1)->is_liftoff());
    CHECK(module->GetCode(2) == nullptr || module->GetCode(2)->is_liftoff());
    CHECK_EQ(1, call_cache_counter);
    {
      i::wasm::WasmSerializer serializer(tester.native_module().raw());
      serialized_size = serializer.GetSerializedNativeModuleSize();
    }
    i::wasm::TriggerTierUp(i_isolate, instance->trusted_data(i_isolate), 1);
  }
  tester.RunCompilerTasks();
  {
    WasmCodeRefScope code_scope;
    CppGCManaged<NativeModule>::Ptr module = tester.native_module();
    CHECK(!module->GetCode(0)->is_liftoff());
    CHECK(!module->GetCode(1)->is_liftoff());
    CHECK(module->GetCode(2) == nullptr || module->GetCode(2)->is_liftoff());
    CHECK_EQ(2, call_cache_counter);
    {
      i::wasm::WasmSerializer serializer(tester.native_module().raw());
      CHECK_LT(serialized_size, serializer.GetSerializedNativeModuleSize());
    }
  }
}

STREAM_TEST(TestModuleWithErrorAfterDataSection) {
  StreamTester tester(isolate);

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 1),                      // section size
      U32V_1(1),                          // functions count
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(6),                          // section size
      U32V_1(1),                          // functions count
      U32V_1(4),                          // body size
      U32V_1(0),                          // locals count
      kExprLocalGet,                      // some code
      0,                                  // some code
      kExprEnd,                           // some code
      kDataSectionCode,                   // section code
      U32V_1(1),                          // section size
      U32V_1(0),                          // data segment count
      kUnknownSectionCode,                // section code
      U32V_1(1),                          // invalid section size
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseRejected());
}

// Test that cached bytes work.
STREAM_TEST(TestDeserializationBypassesCompilation) {
  StreamTester tester(isolate);
  ZoneBuffer wire_bytes = GetValidModuleBytes(tester.zone());
  ZoneBuffer module_bytes =
      GetValidCompiledModuleBytes(isolate, tester.zone(), wire_bytes);
  tester.SetHasCompiledModuleBytes();
  tester.OnBytesReceived(wire_bytes.begin(), wire_bytes.size());
  tester.FinishStreamWithCachedModuleBytes(base::VectorOf(module_bytes));

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseFulfilled());
}

// Test that bad cached bytes don't cause compilation of wire bytes to fail.
STREAM_TEST(TestDeserializationFails) {
  StreamTester tester(isolate);
  ZoneBuffer wire_bytes = GetValidModuleBytes(tester.zone());
  ZoneBuffer module_bytes =
      GetValidCompiledModuleBytes(isolate, tester.zone(), wire_bytes);
  // corrupt header
  uint8_t first_byte = *module_bytes.begin();
  module_bytes.patch_u8(0, first_byte + 1);
  tester.SetHasCompiledModuleBytes();
  tester.OnBytesReceived(wire_bytes.begin(), wire_bytes.size());
  tester.FinishStreamWithCachedModuleBytes(base::VectorOf(module_bytes));

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseFulfilled());
}

// Test that a non-empty function section with a missing code section fails.
STREAM_TEST(TestFunctionSectionWithoutCodeSection) {
  StreamTester tester(isolate);

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 3),                      // section size
      U32V_1(3),                          // functions count
      0,                                  // signature index
      0,                                  // signature index
      0,                                  // signature index
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.FinishStream();

  tester.RunCompilerTasks();

  CHECK(tester.IsPromiseRejected());
}

STREAM_TEST(TestMoreFunctionsCanBeSerializedCallback) {
  // The "more functions can be serialized" callback will only be triggered with
  // dynamic tiering, so skip this test if dynamic tiering is disabled.
  if (!v8_flags.wasm_dynamic_tiering) return;

  // Reduce the caching threshold to 10 bytes so that our three small functions
  // trigger caching.
  FlagScope<int> caching_threshold(&v8_flags.wasm_caching_threshold, 10);
  FlagScope<int> caching_hard_threshold(&v8_flags.wasm_caching_hard_threshold,
                                        10);
  StreamTester tester(isolate);
  bool callback_called = false;
  tester.stream()->SetMoreFunctionsCanBeSerializedCallback(
      [&callback_called](const std::shared_ptr<NativeModule> module) {
        callback_called = true;
      });

  uint8_t code[] = {
      ADD_COUNT(U32V_1(0),                   // locals count
                kExprLocalGet, 0, kExprEnd)  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,  // module header
      SECTION(Type,
              ENTRY_COUNT(1),                      // type count
              SIG_ENTRY_x_x(kI32Code, kI32Code)),  // signature entry
      SECTION(Function, ENTRY_COUNT(3), SIG_INDEX(0), SIG_INDEX(0),
              SIG_INDEX(0)),
      SECTION(Export, ENTRY_COUNT(3),                             // 3 exports
              ADD_COUNT('a'), kExternalFunction, FUNC_INDEX(0),   // "a" (0)
              ADD_COUNT('b'), kExternalFunction, FUNC_INDEX(1),   // "b" (1)
              ADD_COUNT('c'), kExternalFunction, FUNC_INDEX(2)),  // "c" (2)
      kCodeSectionCode,                 // section code
      U32V_1(1 + arraysize(code) * 3),  // section size
      U32V_1(3),                        // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));

  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());

  // Continue executing functions (eventually triggering tier-up) until the
  // callback is called at least once.
  auto* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  std::vector<IndirectHandle<WasmExportedFunction>> exported_functions;
  {
    ErrorThrower thrower{i_isolate, "TestMoreFunctionsCanBeSerializedCallback"};
    DirectHandle<WasmInstanceObject> instance =
        GetWasmEngine()
            ->SyncInstantiate(i_isolate, &thrower, tester.module_object(), {})
            .ToHandleChecked();
    CHECK(!thrower.error());

    for (const char* function_name : {"a", "b", "c"}) {
      exported_functions.push_back(indirect_handle(
          testing::GetExportedFunction(i_isolate, instance, function_name)
              .ToHandleChecked(),
          i_isolate));
    }
  }

  // If Liftoff is enabled, then the callback should only be called after
  // tiering up.
  CHECK_IMPLIES(v8_flags.liftoff, !callback_called);
  while (!callback_called) {
    for (DirectHandle<WasmExportedFunction> exported_function :
         exported_functions) {
      Execution::Call(i_isolate, exported_function,
                      i_isolate->factory()->undefined_value(), {})
          .Check();
    }
    tester.RunCompilerTasks();
  }
}

STREAM_TEST(TestMoreFunctionsCanBeSerializedCallbackWithTimeout) {
  // The "more functions can be serialized" callback will only be triggered with
  // dynamic tiering, so skip this test if dynamic tiering is disabled.
  if (!v8_flags.wasm_dynamic_tiering) return;

  // Reduce the caching threshold to 10 bytes so that our three small functions
  // trigger caching.
  FlagScope<int> caching_threshold(&v8_flags.wasm_caching_threshold, 10);
  FlagScope<int> caching_hard_threshold(&v8_flags.wasm_caching_hard_threshold,
                                        10);
  // Set the caching timeout to 10ms.
  constexpr int kCachingTimeoutMs = 10;
  FlagScope<int> caching_timeout(&v8_flags.wasm_caching_timeout_ms,
                                 kCachingTimeoutMs);
  // Timeouts used in the test below.
  // 1) A very generous timeout during which we expect the caching callback to
  // be called. Some bots are really slow here, especially when executing other
  // tests in parallel, so choose a really large timeout. As we do not expect to
  // run into this timeout, this does not increase test execution time.
  constexpr int caching_expected_timeout_ms = 10'000;
  // 2) A smaller timeout during which we *do not* expect another caching event.
  // We expect to run into this timeout, so do not choose it too long. Also,
  // running into this timeout because it was chosen too small will only make
  // the test pass (flakily), so it is not too critical.
  constexpr int no_caching_expected_timeout_ms = 2 * kCachingTimeoutMs;

  // Use a semaphore to wait for the caching event on the main thread.
  base::Semaphore caching_was_triggered{0};
  StreamTester tester(isolate);
  base::TimeTicks last_time_callback_was_called;
  tester.stream()->SetMoreFunctionsCanBeSerializedCallback(
      [&](const std::shared_ptr<NativeModule> module) {
        base::TimeTicks now = base::TimeTicks::Now();
        int64_t ms_since_last_time =
            (now - last_time_callback_was_called).InMilliseconds();
        // The timeout should have been respected.
        CHECK_LE(kCachingTimeoutMs, ms_since_last_time);
        last_time_callback_was_called = now;
        caching_was_triggered.Signal();
      });

  // This is used when waiting for the semaphore to be signalled. We need to
  // continue running compiler tasks while waiting.
  auto WaitForCaching = [&caching_was_triggered, &tester](int ms) {
    constexpr base::TimeDelta oneMs = base::TimeDelta::FromMilliseconds(1);
    for (int waited_ms = 0; waited_ms < ms; ++waited_ms) {
      if (caching_was_triggered.WaitFor(oneMs)) return true;
      tester.RunCompilerTasks();
    }
    return false;
  };

  uint8_t code[] = {
      ADD_COUNT(U32V_1(0),                   // locals count
                kExprLocalGet, 0, kExprEnd)  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,  // module header
      SECTION(Type,
              ENTRY_COUNT(1),                      // type count
              SIG_ENTRY_x_x(kI32Code, kI32Code)),  // signature entry
      SECTION(Function, ENTRY_COUNT(3), SIG_INDEX(0), SIG_INDEX(0),
              SIG_INDEX(0)),
      SECTION(Export, ENTRY_COUNT(3),                             // 3 exports
              ADD_COUNT('a'), kExternalFunction, FUNC_INDEX(0),   // "a" (0)
              ADD_COUNT('b'), kExternalFunction, FUNC_INDEX(1),   // "b" (1)
              ADD_COUNT('c'), kExternalFunction, FUNC_INDEX(2)),  // "c" (2)
      kCodeSectionCode,                 // section code
      U32V_1(1 + arraysize(code) * 3),  // section size
      U32V_1(3),                        // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));
  tester.OnBytesReceived(code, arraysize(code));

  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());

  auto* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  IndirectHandle<WasmInstanceObject> instance;
  {
    // Create an instance.
    ErrorThrower thrower{i_isolate, "TestMoreFunctionsCanBeSerializedCallback"};
    instance = indirect_handle(
        GetWasmEngine()
            ->SyncInstantiate(i_isolate, &thrower, tester.module_object(), {})
            .ToHandleChecked(),
        i_isolate);
    CHECK(!thrower.error());

    // Execute the first function 100 times (which triggers tier-up and hence
    // caching).
    DirectHandle<WasmExportedFunction> func_a =
        testing::GetExportedFunction(i_isolate, instance, "a")
            .ToHandleChecked();
    DirectHandle<Object> receiver = i_isolate->factory()->undefined_value();
    for (int i = 0; i < 100; ++i) {
      Execution::Call(i_isolate, func_a, receiver, {}).Check();
    }
  }

  // Ensure that background compilation is being executed.
  tester.RunCompilerTasks();

  // The caching callback should be called within the next second (be generous).
  CHECK(WaitForCaching(caching_expected_timeout_ms));

  // There should be no other caching happening within the next 20ms.
  CHECK(!WaitForCaching(no_caching_expected_timeout_ms));

  {
    // Now execute the other two functions 100 times and validate that this
    // triggers another event (but not two).
    DirectHandle<WasmExportedFunction> func_b_and_c[]{
        testing::GetExportedFunction(i_isolate, instance, "b")
            .ToHandleChecked(),
        testing::GetExportedFunction(i_isolate, instance, "c")
            .ToHandleChecked()};
    DirectHandle<Object> receiver = i_isolate->factory()->undefined_value();
    for (int i = 0; i < 100; ++i) {
      for (auto func : func_b_and_c) {
        Execution::Call(i_isolate, func, receiver, {}).Check();
      }
    }
  }

  // Ensure that background compilation is being executed.
  tester.RunCompilerTasks();

  // The caching callback should be called within the next second (be generous).
  CHECK(WaitForCaching(caching_expected_timeout_ms));

  // There should be no other caching happening within the next 20ms.
  CHECK(!WaitForCaching(no_caching_expected_timeout_ms));
}

STREAM_TEST(TestHardCachingThreshold) {
  // The "more functions can be serialized" callback will only be triggered with
  // dynamic tiering, so skip this test if dynamic tiering is disabled.
  if (!v8_flags.wasm_dynamic_tiering) return;

  // Reduce the caching threshold to 1 byte and set the hard threshold to 10
  // bytes so that one small function hits both thresholds.
  FlagScope<int> caching_threshold(&v8_flags.wasm_caching_threshold, 1);
  FlagScope<int> caching_hard_threshold(&v8_flags.wasm_caching_hard_threshold,
                                        10);
  // Set a caching timeout such that the hard threshold has any meaning. This
  // timeout should never be reached.
  constexpr int kCachingTimeoutMs = 1000;
  FlagScope<int> caching_timeout(&v8_flags.wasm_caching_timeout_ms,
                                 kCachingTimeoutMs);

  // Use a semaphore to wait for the caching event on the main thread.
  std::atomic<bool> caching_was_triggered{false};
  StreamTester tester(isolate);
  tester.stream()->SetMoreFunctionsCanBeSerializedCallback(
      [&](const std::shared_ptr<NativeModule>& module) {
        caching_was_triggered = true;
      });

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,  // module header
      SECTION(Type,
              ENTRY_COUNT(1),                      // type count
              SIG_ENTRY_x_x(kI32Code, kI32Code)),  // signature entry
      SECTION(Function, ENTRY_COUNT(1), SIG_INDEX(0)),
      SECTION(Export, ENTRY_COUNT(1),                             // 1 export
              ADD_COUNT('a'), kExternalFunction, FUNC_INDEX(0)),  // "a" (0)
      SECTION(Code,
              U32V_1(1),                              // functions count
              ADD_COUNT(U32V_1(0),                    // locals count
                        kExprLocalGet, 0, kExprEnd))  // body
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());

  CHECK(!caching_was_triggered);

  {
    // Create an instance.
    auto* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
    ErrorThrower thrower{i_isolate, "TestMoreFunctionsCanBeSerializedCallback"};
    DirectHandle<WasmInstanceObject> instance =
        GetWasmEngine()
            ->SyncInstantiate(i_isolate, &thrower, tester.module_object(), {})
            .ToHandleChecked();
    CHECK(!thrower.error());
    CHECK(!caching_was_triggered);

    // Execute the function 100 times (which triggers tier-up and hence
    // caching).
    DirectHandle<WasmExportedFunction> func_a =
        testing::GetExportedFunction(i_isolate, instance, "a")
            .ToHandleChecked();
    DirectHandle<Object> receiver = i_isolate->factory()->undefined_value();
    for (int i = 0; i < 100; ++i) {
      Execution::Call(i_isolate, func_a, receiver, {}).Check();
    }
  }

  // Ensure that background compilation is being executed.
  tester.RunCompilerTasks();

  // Caching should have been triggered now.
  CHECK(caching_was_triggered);
}

// Regression test: if the hard caching threshold is reached while a delayed
// {TriggerCodeCachingAfterTimeoutTask} is pending, the task finds
// {bytes_since_last_chunk_} below the threshold and returns early. It must
// still reset {last_top_tier_compilation_timestamp_}, otherwise no further
// timeout task is ever posted for subsequent tier-up batches.
STREAM_TEST(RegressCachingTimeoutStuckAfterHardThreshold) {
  // The "more functions can be serialized" callback will only be triggered with
  // dynamic tiering, so skip this test if dynamic tiering is disabled.
  if (!v8_flags.wasm_dynamic_tiering) return;
  // With {single_threaded}, caching is always triggered immediately and no
  // timeout task is involved.
  if (v8_flags.single_threaded) return;

  // The soft threshold is tiny, so that tiering up a single function reaches
  // it. The hard threshold is initially huge and lowered after Step 1 once we
  // know the compiled size of a single function.
  FlagScope<int> caching_threshold(&v8_flags.wasm_caching_threshold, 1);
  constexpr int kCachingTimeoutMs = 50;
  FlagScope<int> caching_timeout(&v8_flags.wasm_caching_timeout_ms,
                                 kCachingTimeoutMs);
  FlagScope<int> caching_hard_threshold(&v8_flags.wasm_caching_hard_threshold,
                                        1'000'000);

  base::Semaphore caching_was_triggered{0};
  StreamTester tester(isolate);
  tester.stream()->SetMoreFunctionsCanBeSerializedCallback(
      [&](const std::shared_ptr<NativeModule>& module) {
        caching_was_triggered.Signal();
      });

  // Wait for up to {ms} milliseconds for a caching event, running compiler
  // tasks in between.
  auto WaitForCaching = [&caching_was_triggered, &tester](int ms) {
    constexpr base::TimeDelta kOneMs = base::TimeDelta::FromMilliseconds(1);
    for (int waited_ms = 0; waited_ms < ms; ++waited_ms) {
      if (caching_was_triggered.WaitFor(kOneMs)) return true;
      tester.RunCompilerTasks();
    }
    return false;
  };

  uint8_t code[] = {
      ADD_COUNT(U32V_1(0),                   // locals count
                kExprLocalGet, 0, kExprEnd)  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,  // module header
      SECTION(Type,
              ENTRY_COUNT(1),                      // type count
              SIG_ENTRY_x_x(kI32Code, kI32Code)),  // signature entry
      SECTION(Function, ENTRY_COUNT(4), SIG_INDEX(0), SIG_INDEX(0),
              SIG_INDEX(0), SIG_INDEX(0)),
      SECTION(Export, ENTRY_COUNT(4),                             // 4 exports
              ADD_COUNT('a'), kExternalFunction, FUNC_INDEX(0),   // "a" (0)
              ADD_COUNT('b'), kExternalFunction, FUNC_INDEX(1),   // "b" (1)
              ADD_COUNT('c'), kExternalFunction, FUNC_INDEX(2),   // "c" (2)
              ADD_COUNT('d'), kExternalFunction, FUNC_INDEX(3)),  // "d" (3)
      kCodeSectionCode,                 // section code
      U32V_1(1 + arraysize(code) * 4),  // section size
      U32V_1(4),                        // functions count
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  for (int i = 0; i < 4; ++i) {
    tester.OnBytesReceived(code, arraysize(code));
  }
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());

  Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  IndirectHandle<WasmInstanceObject> instance;
  {
    ErrorThrower thrower{i_isolate, "RegressCachingTimeoutStuckAfterHard"};
    instance = indirect_handle(
        GetWasmEngine()
            ->SyncInstantiate(i_isolate, &thrower, tester.module_object(), {})
            .ToHandleChecked(),
        i_isolate);
    CHECK(!thrower.error());
  }

  // Step 1: Tier up one function. This passes the soft threshold (but not the
  // hard threshold), hence schedules a delayed caching task and sets
  // {last_top_tier_compilation_timestamp_}.
  {
    DisallowGarbageCollection no_gc;
    i::wasm::TriggerTierUp(i_isolate, instance->trusted_data(i_isolate), 0);
  }
  tester.RunCompilerTasks();
  size_t one_func_size = 0;
  {
    WasmCodeRefScope code_scope;
    CppGCManaged<NativeModule>::Ptr module = tester.native_module();
    CHECK(module->GetCode(0) != nullptr && !module->GetCode(0)->is_liftoff());
    one_func_size = module->GetCode(0)->instructions().size();
    CHECK_LT(0, one_func_size);
  }

  // Set the hard threshold to 2x a single function's code size, so that a
  // single function stays below it while two or more functions reach it.
  v8_flags.wasm_caching_hard_threshold.Set(static_cast<int>(2 * one_func_size));

  // Step 2: Before the timeout expires, tier up more functions such that the
  // hard threshold is reached. This triggers caching immediately and resets
  // {bytes_since_last_chunk_}, while the delayed task from Step 1 is still
  // pending.
  {
    DisallowGarbageCollection no_gc;
    i::wasm::TriggerTierUp(i_isolate, instance->trusted_data(i_isolate), 1);
    i::wasm::TriggerTierUp(i_isolate, instance->trusted_data(i_isolate), 2);
  }
  tester.RunCompilerTasks();
  {
    WasmCodeRefScope code_scope;
    CppGCManaged<NativeModule>::Ptr module = tester.native_module();
    size_t total = 0;
    for (int i = 0; i < 3; ++i) {
      CHECK(module->GetCode(i) != nullptr && !module->GetCode(i)->is_liftoff());
      total += module->GetCode(i)->instructions().size();
    }
    CHECK_LE(static_cast<size_t>(v8_flags.wasm_caching_hard_threshold), total);
  }
  CHECK(WaitForCaching(10'000));

  // Step 3: Wait for the pending delayed task to run. It finds
  // {bytes_since_last_chunk_ == 0} and returns early without triggering
  // another caching event.
  CHECK(!WaitForCaching(3 * kCachingTimeoutMs));

  // Step 4: Tier up another function, passing the soft (but not the hard)
  // threshold again. This must schedule a new timeout task and eventually
  // trigger caching.
  {
    DisallowGarbageCollection no_gc;
    i::wasm::TriggerTierUp(i_isolate, instance->trusted_data(i_isolate), 3);
  }
  tester.RunCompilerTasks();
  CHECK_WITH_MSG(WaitForCaching(10'000),
                 "no caching event after the timeout task returned early");
}

// Test that a compile error contains the name of the function, even if the name
// section is not present at the time the error is detected.
STREAM_TEST(TestCompileErrorFunctionName) {
  const uint8_t bytes_module_with_code[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(2),                          // section size
      U32V_1(1),                          // functions count
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(4),                          // section size
      U32V_1(1),                          // functions count
      2,                                  // body size
      0,                                  // local definitions count
      kExprNop,                           // body
  };

  const uint8_t bytes_names[] = {
      kUnknownSectionCode,                 // section code
      U32V_1(11),                          // section size
      4,                                   // section name length
      'n',                                 // section name
      'a',                                 // section name
      'm',                                 // section name
      'e',                                 // section name
      NameSectionKindCode::kFunctionCode,  // name section kind
      4,                                   // name section kind length
      1,                                   // num function names
      0,                                   // function index
      1,                                   // function name length
      'f',                                 // function name
  };

  for (bool late_names : {false, true}) {
    StreamTester tester(isolate);

    tester.OnBytesReceived(bytes_module_with_code,
                           arraysize(bytes_module_with_code));
    if (late_names) tester.RunCompilerTasks();
    tester.OnBytesReceived(bytes_names, arraysize(bytes_names));
    tester.FinishStream();

    tester.RunCompilerTasks();

    CHECK(tester.IsPromiseRejected());
    CHECK_EQ(
        "CompileError: WebAssembly.compileStreaming(): Compiling function "
        "#0:\"f\" failed: function body must end with \"end\" opcode @+26",
        tester.error_message());
  }
}

STREAM_TEST(TestSetModuleCodeSection) {
  StreamTester tester(isolate);

  uint8_t code[] = {
      U32V_1(1),                  // functions count
      U32V_1(4),                  // body size
      U32V_1(0),                  // locals count
      kExprLocalGet, 0, kExprEnd  // body
  };

  const uint8_t bytes[] = {
      WASM_MODULE_HEADER,                 // module header
      kTypeSectionCode,                   // section code
      U32V_1(1 + SIZEOF_SIG_ENTRY_x_x),   // section size
      U32V_1(1),                          // type count
      SIG_ENTRY_x_x(kI32Code, kI32Code),  // signature entry
      kFunctionSectionCode,               // section code
      U32V_1(1 + 1),                      // section size
      U32V_1(1),                          // functions count
      0,                                  // signature index
      kCodeSectionCode,                   // section code
      U32V_1(arraysize(code)),            // section size
  };

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.OnBytesReceived(code, arraysize(code));
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK_EQ(tester.native_module()->module()->code.offset(), arraysize(bytes));
  CHECK_EQ(tester.native_module()->module()->code.length(), arraysize(code));
  CHECK(tester.IsPromiseFulfilled());
}

// Test that profiler does not crash when module is only partly compiled.
STREAM_TEST(TestProfilingMidStreaming) {
  StreamTester tester(isolate);
  Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  Zone* zone = tester.zone();

  // Build module with one exported (named) function.
  ZoneBuffer buffer(zone);
  {
    WasmModuleBuilder builder(zone);
    WasmFunctionBuilder* f = builder.AddFunction(TestSignatures::v_v());
    f->EmitCode({kExprEnd});
    builder.AddExport("foo", f);
    builder.WriteTo(&buffer);
  }

  // Start profiler to force code logging.
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(isolate);
  cpu_profiler->StartProfiling(v8::String::Empty(isolate),
                               v8::CpuProfilingOptions{});

  // Send incomplete wire bytes and start compilation.
  tester.OnBytesReceived(buffer.begin(), buffer.end() - buffer.begin());
  tester.RunCompilerTasks();

  // Trigger code logging explicitly like the profiler would do.
  CHECK(WasmCode::ShouldBeLogged(i_isolate));
  GetWasmEngine()->LogOutstandingCodesForIsolate(i_isolate);
  CHECK(tester.IsPromisePending());

  // Finalize stream, stop profiler and clean up.
  tester.FinishStream();
  tester.RunCompilerTasks();
  CHECK(tester.IsPromiseFulfilled());
  v8::CpuProfile* profile =
      cpu_profiler->StopProfiling(v8::String::Empty(isolate));
  profile->Delete();
  cpu_profiler->Dispose();
}

STREAM_TEST(TierDownWithError) {
  // https://crbug.com/1160031
  StreamTester tester(isolate);
  Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  Zone* zone = tester.zone();

  ZoneBuffer buffer(zone);
  {
    WasmModuleBuilder builder(zone);
    // Type error at i32.add.
    builder.AddFunction(TestSignatures::v_v())->Emit(kExprI32Add);
    builder.WriteTo(&buffer);
  }

  GetWasmEngine()->EnterDebuggingForIsolate(i_isolate);

  tester.OnBytesReceived(buffer.begin(), buffer.size());
  tester.FinishStream();
  tester.RunCompilerTasks();
}

STREAM_TEST(Regress1334651) {
  StreamTester tester(isolate);

  const uint8_t bytes[] = {WASM_MODULE_HEADER, SECTION(Code, ENTRY_COUNT(0)),
                           SECTION(Unknown, 0)};

  tester.OnBytesReceived(bytes, arraysize(bytes));
  tester.FinishStream();
  tester.RunCompilerTasks();
}

STREAM_TEST(StreamingErrorCrashKeyReused) {
  struct State {
    int alloc_count = 0;
    int set_count = 0;
    std::string last_value;
  };
  static int dummy_key = 0;
  static State* state = nullptr;
  State local_state;
  state = &local_state;

  v8::V8::SetCrashKeyCallbacks(
      [](const char key[], v8::CrashKeySize size) -> v8::CrashKey {
        CHECK_EQ(0, strcmp(key, "v8-wasm-streaming-error"));
        CHECK_EQ(v8::CrashKeySize::Size1024, size);
        ++state->alloc_count;
        return &dummy_key;
      },
      [](v8::CrashKey key, std::string_view value) {
        CHECK_EQ(&dummy_key, key);
        ++state->set_count;
        state->last_value = std::string(value);
      });

  {
    StreamTester tester(isolate);
    const uint8_t truncated_header[] = {0x00, 0x01, 0x02, 0x03};
    tester.OnBytesReceived(truncated_header, arraysize(truncated_header));
    tester.FinishStream();
    tester.RunCompilerTasks();
    CHECK(tester.IsPromiseRejected());
    CHECK_EQ(1, local_state.alloc_count);
    CHECK_EQ(1, local_state.set_count);
    CHECK_EQ("StreamingDecoder failed", local_state.last_value);
  }

  {
    StreamTester tester(isolate);
    const uint8_t invalid_header[] = {0x00, 0x01, 0x02, 0x03,
                                      0x04, 0x05, 0x06, 0x07};
    tester.OnBytesReceived(invalid_header, arraysize(invalid_header));
    tester.FinishStream();
    tester.RunCompilerTasks();
    CHECK(tester.IsPromiseRejected());
    CHECK_EQ(1, local_state.alloc_count);
    CHECK_EQ(2, local_state.set_count);
    CHECK(local_state.last_value.starts_with("ModuleDecoder: "));
  }

  // A secondary (e.g. worker) Isolate uses the process-wide callbacks
  // registered via V8::SetCrashKeyCallbacks.
  {
    std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
        v8::ArrayBuffer::Allocator::NewDefaultAllocator());
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = allocator.get();
    v8::Isolate* worker_isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope isolate_scope(worker_isolate);
      v8::HandleScope handle_scope(worker_isolate);
      v8::Local<v8::Context> worker_context = v8::Context::New(worker_isolate);
      v8::Context::Scope context_scope(worker_context);

      StreamTester tester(worker_isolate);
      const uint8_t truncated_header[] = {0x00, 0x01, 0x02, 0x03};
      tester.OnBytesReceived(truncated_header, arraysize(truncated_header));
      tester.FinishStream();
      tester.RunCompilerTasks();
      CHECK(tester.IsPromiseRejected());
      CHECK_EQ(1, local_state.alloc_count);
      CHECK_EQ(3, local_state.set_count);
      CHECK_EQ("StreamingDecoder failed", local_state.last_value);
    }
    worker_isolate->Dispose();
  }

  // Eager baseline compilation failing after OnFinishedStream (via
  // CompilationStateCallback -> DoSync<Fail>() in async mode, or synchronously
  // in OnFinishedStream in single-threaded mode).
  if (!i::v8_flags.wasm_jitless) {
    i::FlagScope<bool> eager_compile(&i::v8_flags.wasm_lazy_compilation, false);
    i::FlagScope<int> tasks_scope(&i::v8_flags.wasm_num_compilation_tasks,
                                  i::v8_flags.single_threaded
                                      ? 0
                                      : i::v8_flags.wasm_num_compilation_tasks);
    StreamTester tester(isolate);
    ZoneBuffer buffer(tester.zone());
    WasmModuleBuilder builder(tester.zone());
    builder.AddFunction(TestSignatures::v_v())->Emit(kExprI32Add);
    builder.WriteTo(&buffer);
    tester.OnBytesReceived(buffer.begin(), buffer.size());
    tester.FinishStream();
    tester.RunCompilerTasks();
    CHECK(tester.IsPromiseRejected());
    CHECK_EQ(1, local_state.alloc_count);
    CHECK_EQ(4, local_state.set_count);
    const char* expected_reason = i::v8_flags.wasm_num_compilation_tasks == 0
                                      ? "CompilationState failed"
                                      : "CompilationStateCallback failed";
    CHECK_EQ(expected_reason, local_state.last_value);
  }

  // Lazy validation failing during streaming (via ValidateFunctionsStreamingJob
  // -> OnFinishedStream).
  {
    i::FlagScope<bool> lazy_compile(&i::v8_flags.wasm_lazy_compilation, true);
    StreamTester tester(isolate);
    ZoneBuffer buffer(tester.zone());
    WasmModuleBuilder builder(tester.zone());
    builder.AddFunction(TestSignatures::v_v())->Emit(kExprI32Add);
    builder.WriteTo(&buffer);
    tester.OnBytesReceived(buffer.begin(), buffer.size());
    tester.FinishStream();
    tester.RunCompilerTasks();
    CHECK(tester.IsPromiseRejected());
    CHECK_EQ(1, local_state.alloc_count);
    CHECK_EQ(i::v8_flags.wasm_jitless ? 4 : 5, local_state.set_count);
    CHECK(local_state.last_value.starts_with("FunctionValidation: "));
    CHECK(local_state.last_value.ends_with(" [revalidation failed]"));
  }

  v8::V8::SetCrashKeyCallbacks(nullptr, nullptr);
  state = nullptr;
  CHECK(!i::V8::HasCrashKeyCallbacks());
}

STREAM_TEST(TestCompilationHintsInliningDuringStreaming) {
  if (i::v8_flags.wasm_jitless) return;
  EXPERIMENTAL_FLAG_SCOPE(compilation_hints);
  FLAG_VALUE_SCOPE(liftoff_only, false);

  const uint8_t caller_code[] = {
      ADD_COUNT(U32V_1(0),                     // locals count
                kExprLocalGet, 0,              // local.get 0
                kExprCallFunction, U32V_1(1),  // call 1
                kExprEnd)                      // end
  };
  const uint8_t callee_code[] = {
      ADD_COUNT(U32V_1(0),                   // locals count
                kExprLocalGet, 0, kExprEnd)  // local.get 0; end
  };

  struct TestConfig {
    bool use_liftoff;
    int tier_mask;
  };
  const TestConfig configs[] = {
      {.use_liftoff = true, .tier_mask = 0},
      {.use_liftoff = true, .tier_mask = 1},
      {.use_liftoff = false, .tier_mask = 0},
  };
  for (size_t i = 0; i < arraysize(configs); ++i) {
    FLAG_VALUE_SCOPE(liftoff, configs[i].use_liftoff);
    FLAG_VALUE_SCOPE(wasm_tier_mask_for_testing, configs[i].tier_mask);
    StreamTester tester(isolate);

    const uint8_t bytes_before_bodies[] = {
        WASM_MODULE_HEADER,
        SECTION(Type, ENTRY_COUNT(1), SIG_ENTRY_x_x(kI32Code, kI32Code)),
        SECTION(Function, ENTRY_COUNT(2), SIG_INDEX(0), SIG_INDEX(0)),
        // Vary the export name so each iteration has a distinct prefix hash.
        SECTION(Export, ENTRY_COUNT(1),
                ADD_COUNT(static_cast<uint8_t>('a' + i)), kExternalFunction,
                FUNC_INDEX(0)),
        SECTION(Unknown,
                ADD_COUNT('m', 'e', 't', 'a', 'd', 'a', 't', 'a', '.', 'c', 'o',
                          'd', 'e', '.', 'c', 'o', 'm', 'p', 'i', 'l', 'a', 't',
                          'i', 'o', 'n', '_', 'p', 'r', 'i', 'o', 'r', 'i', 't',
                          'y'),
                ENTRY_COUNT(1), 0 /* func_index */, 0 /* byte_offset */,
                ADD_COUNT(0 /* compilation_priority */,
                          0 /* optimization_priority */)),
        SECTION(Unknown,
                ADD_COUNT('m', 'e', 't', 'a', 'd', 'a', 't', 'a', '.', 'c', 'o',
                          'd', 'e', '.', 'i', 'n', 's', 't', 'r', '_', 'f', 'r',
                          'e', 'q'),
                ENTRY_COUNT(2),                                  // 2 functions
                0 /* func_index */, ENTRY_COUNT(1),              // 1 hint
                3 /* byte_offset */, ADD_COUNT(64 /* freq */),   // call 1
                1 /* func_index */, ENTRY_COUNT(1),              // 1 hint
                1 /* byte_offset */, ADD_COUNT(64 /* freq */)),  // local.get 0
        kCodeSectionCode,
        U32V_1(1 + arraysize(caller_code) + arraysize(callee_code)),
        U32V_1(2),
    };

    // Receive module header, sections, and caller body, then run compiler
    // tasks before callee's body has arrived.
    tester.OnBytesReceived(bytes_before_bodies, arraysize(bytes_before_bodies));
    tester.OnBytesReceived(caller_code, arraysize(caller_code));
    tester.RunCompilerTasks();
    CHECK(tester.IsPromisePending());

    // Now deliver callee's body and finish the stream.
    tester.OnBytesReceived(callee_code, arraysize(callee_code));
    tester.FinishStream();
    tester.RunCompilerTasks();
    CHECK(tester.IsPromiseFulfilled());
  }
}

// Regression test for crbug.com/580857997: finishing a stream (success,
// decoding/validation failure, baseline compilation failure, or
// deserialization) must schedule a non-nestable foreground task rather than
// completing synchronously inside an API interrupt.
STREAM_TEST(FinishStreamInApiInterruptIsDeferred) {
  FlagScope<bool> no_cache(&v8_flags.wasm_native_module_cache, false);
  Zone zone(reinterpret_cast<i::Isolate*>(isolate)->allocator(), ZONE_NAME);
  ZoneBuffer valid_bytes = GetValidModuleBytes(&zone);
  ZoneBuffer cached_bytes =
      GetValidCompiledModuleBytes(isolate, &zone, valid_bytes);
  ZoneBuffer invalid_bytes = GetModuleWithInvalidSection(&zone);
  ZoneBuffer invalid_code_bytes(&zone);
  {
    WasmModuleBuilder builder(&zone);
    builder.AddFunction(TestSignatures::v_v())
        ->EmitCode({kExprI32Add, kExprEnd});
    builder.WriteTo(&invalid_code_bytes);
  }

  StreamTester success_tester(isolate);
  // Pre-compile the functions so FinishStream() is the last finisher.
  success_tester.OnBytesReceived(valid_bytes.begin(), valid_bytes.size());
  success_tester.RunCompilerTasks();
  CHECK(success_tester.IsPromisePending());

  StreamTester compile_error_tester(isolate);
  {
    // Disable lazy compilation so the invalid function body fails in
    // CompilationState rather than ValidateFunctionsStreamingJob.
    FlagScope<bool> eager_compile(&v8_flags.wasm_lazy_compilation, false);
    compile_error_tester.OnBytesReceived(invalid_code_bytes.begin(),
                                         invalid_code_bytes.size());
    compile_error_tester.RunCompilerTasks();
    CHECK(compile_error_tester.IsPromisePending());
  }

  StreamTester error_tester(isolate);
  StreamTester cached_tester(isolate);
  cached_tester.SetHasCompiledModuleBytes();

  auto interrupt_compilation = std::make_unique<v8::WasmModuleCompilation>();
  interrupt_compilation->SetHasCompiledModuleBytes();

  struct InterruptData {
    MockPlatform* platform;
    ZoneBuffer* valid_bytes;
    ZoneBuffer* cached_bytes;
    ZoneBuffer* invalid_bytes;
    StreamTester* success_tester;
    StreamTester* compile_error_tester;
    StreamTester* error_tester;
    StreamTester* cached_tester;
    v8::WasmModuleCompilation* interrupt_compilation;
    bool interrupt_compilation_resolved = false;
    bool interrupt_ran = false;
  } data{platform,       &valid_bytes,    &cached_bytes,
         &invalid_bytes, &success_tester, &compile_error_tester,
         &error_tester,  &cached_tester,  interrupt_compilation.get()};

  isolate->RequestInterrupt(
      [](v8::Isolate* isolate, void* raw_data) {
        i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
        CHECK(i_isolate->is_executing_api_interrupt());
        auto* d = static_cast<InterruptData*>(raw_data);

        d->success_tester->FinishStream();
        CHECK(d->success_tester->IsPromisePending());

        d->compile_error_tester->FinishStream();
        CHECK(d->compile_error_tester->IsPromisePending());

        d->error_tester->OnBytesReceived(d->invalid_bytes->begin(),
                                         d->invalid_bytes->size());
        d->error_tester->FinishStream();
        CHECK(d->error_tester->IsPromisePending());

        d->cached_tester->OnBytesReceived(d->valid_bytes->begin(),
                                          d->valid_bytes->size());
        d->cached_tester->FinishStreamWithCachedModuleBytes(
            base::VectorOf(*d->cached_bytes));
        // Aborting after FinishStreamWithCachedModuleBytes must be a no-op even
        // while the FinishCompilation task is still pending.
        d->cached_tester->stream()->Abort();
        CHECK(d->cached_tester->IsPromisePending());

        d->interrupt_compilation->OnBytesReceived(d->valid_bytes->begin(),
                                                  d->valid_bytes->size());
        d->interrupt_compilation->Finish(
            isolate,
            [&](WasmStreaming::ModuleCachingInterface& caching_interface) {
              CHECK(caching_interface.SetCachedCompiledModuleBytes(
                  base::VectorOf(*d->cached_bytes)));
            },
            [d](std::variant<Local<v8::WasmModuleObject>, Local<v8::Value>>
                    module_or_error) {
              CHECK(std::holds_alternative<Local<v8::WasmModuleObject>>(
                  module_or_error));
              d->interrupt_compilation_resolved = true;
            });
        CHECK(!d->interrupt_compilation_resolved);

        // Pumping nestable tasks inside the interrupt must not execute the
        // non-nestable foreground completion tasks.
        d->platform->ExecuteNestedTasks();
        CHECK(d->success_tester->IsPromisePending());
        CHECK(d->compile_error_tester->IsPromisePending());
        CHECK(d->error_tester->IsPromisePending());
        CHECK(d->cached_tester->IsPromisePending());
        CHECK(!d->interrupt_compilation_resolved);

        d->interrupt_ran = true;
      },
      &data);

  reinterpret_cast<i::Isolate*>(isolate)->stack_guard()->HandleInterrupts();
  CHECK(data.interrupt_ran);
  CHECK(success_tester.IsPromisePending());
  CHECK(compile_error_tester.IsPromisePending());
  CHECK(error_tester.IsPromisePending());
  CHECK(cached_tester.IsPromisePending());
  CHECK(!data.interrupt_compilation_resolved);

  success_tester.RunCompilerTasks();
  CHECK(success_tester.IsPromiseFulfilled());
  CHECK(compile_error_tester.IsPromiseRejected());
  CHECK(error_tester.IsPromiseRejected());
  CHECK(cached_tester.IsPromiseFulfilled());
  CHECK(data.interrupt_compilation_resolved);

  // Also verify that StreamTester (like v8::WasmStreaming::Finish) always
  // defers completion and failure to a foreground task even when JavaScript
  // execution is allowed on the Isolate (e.g. inside Blink's
  // ScriptForbiddenScope, which does not set DisallowJavascriptExecutionScope;
  // see crbug.com/590127500).
  StreamTester normal_success_tester(isolate);
  normal_success_tester.OnBytesReceived(valid_bytes.begin(),
                                        valid_bytes.size());
  normal_success_tester.RunCompilerTasks();
  CHECK(normal_success_tester.IsPromisePending());

  StreamTester normal_compile_error_tester(isolate);
  {
    FlagScope<bool> eager_compile(&v8_flags.wasm_lazy_compilation, false);
    normal_compile_error_tester.OnBytesReceived(invalid_code_bytes.begin(),
                                                invalid_code_bytes.size());
    normal_compile_error_tester.RunCompilerTasks();
    CHECK(normal_compile_error_tester.IsPromisePending());
  }

  StreamTester normal_error_tester(isolate);
  normal_error_tester.OnBytesReceived(invalid_bytes.begin(),
                                      invalid_bytes.size());

  StreamTester normal_cached_tester(isolate);
  normal_cached_tester.SetHasCompiledModuleBytes();
  normal_cached_tester.OnBytesReceived(valid_bytes.begin(), valid_bytes.size());

  normal_success_tester.FinishStream();
  CHECK(normal_success_tester.IsPromisePending());
  normal_compile_error_tester.FinishStream();
  CHECK(normal_compile_error_tester.IsPromisePending());
  normal_error_tester.FinishStream();
  CHECK(normal_error_tester.IsPromisePending());
  normal_cached_tester.FinishStreamWithCachedModuleBytes(
      base::VectorOf(cached_bytes));
  CHECK(normal_cached_tester.IsPromisePending());

  normal_success_tester.RunCompilerTasks();
  CHECK(normal_success_tester.IsPromiseFulfilled());
  CHECK(normal_compile_error_tester.IsPromiseRejected());
  CHECK(normal_error_tester.IsPromiseRejected());
  CHECK(normal_cached_tester.IsPromiseFulfilled());

  // Conversely, WasmModuleCompilation::Finish (which finishes cached-module
  // deserialization synchronously by default, see
  // TestDestroyDuringDeserializationFinish below) must still defer when
  // JavaScript execution is disallowed or inside an API interrupt.
  auto no_js_compilation = std::make_unique<v8::WasmModuleCompilation>();
  no_js_compilation->SetHasCompiledModuleBytes();
  no_js_compilation->OnBytesReceived(valid_bytes.begin(), valid_bytes.size());
  bool no_js_resolved = false;
  {
    v8::Isolate::DisallowJavascriptExecutionScope no_js(
        isolate,
        v8::Isolate::DisallowJavascriptExecutionScope::THROW_ON_FAILURE);
    no_js_compilation->Finish(
        isolate,
        [&](WasmStreaming::ModuleCachingInterface& caching_interface) {
          CHECK(caching_interface.SetCachedCompiledModuleBytes(
              base::VectorOf(cached_bytes)));
        },
        [&](std::variant<Local<v8::WasmModuleObject>, Local<v8::Value>>
                module_or_error) {
          CHECK(std::holds_alternative<Local<v8::WasmModuleObject>>(
              module_or_error));
          no_js_resolved = true;
        });
    CHECK(!no_js_resolved);
  }
  platform->ExecuteTasks();
  CHECK(no_js_resolved);
}

STREAM_TEST(TestDestroyDuringDeserializationFinish) {
  FlagScope<bool> no_cache(&v8_flags.wasm_native_module_cache, false);
  Zone zone(reinterpret_cast<i::Isolate*>(isolate)->allocator(), ZONE_NAME);
  ZoneBuffer wire_bytes = GetValidModuleBytes(&zone);
  ZoneBuffer module_bytes =
      GetValidCompiledModuleBytes(isolate, &zone, wire_bytes);

  auto compilation = std::make_unique<v8::WasmModuleCompilation>();
  compilation->SetHasCompiledModuleBytes();
  compilation->OnBytesReceived(wire_bytes.begin(), wire_bytes.size());
  bool resolved = false;
  compilation->Finish(
      isolate,
      [&](WasmStreaming::ModuleCachingInterface& caching_interface) {
        CHECK(caching_interface.SetCachedCompiledModuleBytes(
            base::VectorOf(module_bytes)));
        // Allocate and fill a buffer of sizeof(StreamingDecoder) after
        // {FinishCompile} has dropped {AsyncCompileJob::stream_} and
        // {resolution_callback} has destroyed {compilation}.
        auto overwrite = std::make_unique<uint8_t[]>(sizeof(StreamingDecoder));
        std::memset(overwrite.get(), 0xaa, sizeof(StreamingDecoder));
      },
      [&](std::variant<Local<v8::WasmModuleObject>, Local<v8::Value>>
              module_or_error) {
        CHECK(std::holds_alternative<Local<v8::WasmModuleObject>>(
            module_or_error));
        resolved = true;
        compilation.reset();
      });
  CHECK(resolved);
}

STREAM_TEST(Regress591224147) {
  FLAG_VALUE_SCOPE(wasm_native_module_cache, true);

  // Module without a code section: OnFinishedStream looks it up directly in the
  // NativeModuleCache rather than going through ProcessCodeSectionHeader.
  const uint8_t bytes[] = {WASM_MODULE_HEADER};

  // First compile with wasm_num_compilation_tasks > 0 so the cached
  // NativeModule retains valid blocking compile job handles.
  StreamTester tester1(isolate);
  {
    FLAG_VALUE_SCOPE(wasm_num_compilation_tasks, 1);
    tester1.OnBytesReceived(bytes, arraysize(bytes));
    size_t valid_handles_before = platform->NumValidJobHandles();
    tester1.FinishStream();
    CHECK_GT(platform->NumValidJobHandles(), valid_handles_before);
    tester1.RunCompilerTasks();
    CHECK(tester1.IsPromiseFulfilled());
  }

  // Subsequent streaming compilations with wasm_num_compilation_tasks == 0
  // that hit the NativeModuleCache must not join the cached module's compile
  // jobs, since JobHandle::Join() is not thread-safe across concurrent cache
  // hits. Bracket FinishStream() directly (before RunCompilerTasks()
  // allocates on the heap) so unrelated GC jobs do not affect
  // NumValidJobHandles().
  {
    FLAG_VALUE_SCOPE(wasm_num_compilation_tasks, 0);
    StreamTester tester2(isolate);
    tester2.OnBytesReceived(bytes, arraysize(bytes));
    size_t valid_handles_before = platform->NumValidJobHandles();
    CHECK_GT(valid_handles_before, 0u);
    tester2.FinishStream();
    CHECK_EQ(valid_handles_before, platform->NumValidJobHandles());
    tester2.RunCompilerTasks();
    CHECK(tester2.IsPromiseFulfilled());
    CHECK_EQ(tester1.native_module().raw(), tester2.native_module().raw());
  }

  // Also test a cache hit when the cached module's blocking compile jobs have
  // already been joined (via SyncCompile).
  const uint8_t bytes2[] = {WASM_MODULE_HEADER, SECTION(Unknown, 0)};
  {
    FLAG_VALUE_SCOPE(wasm_num_compilation_tasks, 0);
    Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
    ErrorThrower thrower(i_isolate, "Regress591224147");
    DirectHandle<WasmModuleObject> sync_module =
        GetWasmEngine()
            ->SyncCompile(i_isolate,
                          WasmEnabledFeatures::FromIsolate(i_isolate),
                          CompileTimeImports{}, &thrower,
                          base::UniqueCopyOf(base::VectorOf(bytes2)))
            .ToHandleChecked();
    CHECK(!thrower.error());

    StreamTester tester3(isolate);
    tester3.OnBytesReceived(bytes2, arraysize(bytes2));
    tester3.FinishStream();
    tester3.RunCompilerTasks();
    CHECK(tester3.IsPromiseFulfilled());
    CHECK_EQ(sync_module->native_module().raw(), tester3.native_module().raw());
  }
}

#undef STREAM_TEST

}  // namespace v8::internal::wasm
