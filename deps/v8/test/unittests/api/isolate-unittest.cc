// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/isolate.h"

#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "include/libplatform/libplatform.h"
#include "include/v8-function.h"
#include "include/v8-platform.h"
#include "include/v8-script.h"
#include "include/v8-template.h"
#include "src/api/api-inl.h"
#include "src/base/platform/platform.h"
#include "src/base/platform/semaphore.h"
#include "src/heap/local-heap-inl.h"
#include "src/init/v8.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {

using IsolateTest = TestWithIsolate;

namespace {

class MemoryPressureTask : public v8::Task {
 public:
  MemoryPressureTask(Isolate* isolate, base::Semaphore* semaphore)
      : isolate_(isolate), semaphore_(semaphore) {}
  ~MemoryPressureTask() override = default;
  MemoryPressureTask(const MemoryPressureTask&) = delete;
  MemoryPressureTask& operator=(const MemoryPressureTask&) = delete;

  // v8::Task implementation.
  void Run() override {
    isolate_->MemoryPressureNotification(MemoryPressureLevel::kCritical);
    semaphore_->Signal();
  }

 private:
  Isolate* isolate_;
  base::Semaphore* semaphore_;
};

}  // namespace

// Check that triggering a memory pressure notification on the isolate thread
// doesn't request a GC interrupt.
TEST_F(IsolateTest, MemoryPressureNotificationForeground) {
  internal::Isolate* i_isolate =
      reinterpret_cast<internal::Isolate*>(isolate());

  ASSERT_FALSE(i_isolate->stack_guard()->CheckGC());
  isolate()->MemoryPressureNotification(MemoryPressureLevel::kCritical);
  ASSERT_FALSE(i_isolate->stack_guard()->CheckGC());
}

// Check that triggering a memory pressure notification on an background thread
// requests a GC interrupt.
TEST_F(IsolateTest, MemoryPressureNotificationBackground) {
  internal::Isolate* i_isolate =
      reinterpret_cast<internal::Isolate*>(isolate());

  base::Semaphore semaphore(0);

  internal::V8::GetCurrentPlatform()->PostTaskOnWorkerThread(
      TaskPriority::kUserVisible,
      std::make_unique<MemoryPressureTask>(isolate(), &semaphore));

  semaphore.Wait();

  ASSERT_TRUE(i_isolate->stack_guard()->CheckGC());
  v8::platform::PumpMessageLoop(internal::V8::GetCurrentPlatform(), isolate());
}

using IncumbentContextTest = TestWithIsolate;

// Check that Isolate::GetIncumbentContext() returns the correct one in basic
// scenarios.
TEST_F(IncumbentContextTest, Basic) {
  auto Str = [&](const char* s) {
    return String::NewFromUtf8(isolate(), s).ToLocalChecked();
  };
  auto Run = [&](Local<Context> context, const char* script) {
    Context::Scope scope(context);
    return Script::Compile(context, Str(script))
        .ToLocalChecked()
        ->Run(context)
        .ToLocalChecked();
  };

  // Set up the test environment; three contexts with getIncumbentGlobal()
  // function.
  Local<FunctionTemplate> get_incumbent_global = FunctionTemplate::New(
      isolate(), [](const FunctionCallbackInfo<Value>& info) {
        Local<Context> incumbent_context =
            info.GetIsolate()->GetIncumbentContext();
        info.GetReturnValue().Set(incumbent_context->Global());
      });
  Local<ObjectTemplate> global_template = ObjectTemplate::New(isolate());
  global_template->Set(isolate(), "getIncumbentGlobal", get_incumbent_global);

  Local<Context> context_a = Context::New(isolate(), nullptr, global_template);
  Local<Context> context_b = Context::New(isolate(), nullptr, global_template);
  Local<Context> context_c = Context::New(isolate(), nullptr, global_template);
  Local<Object> global_a = context_a->Global();
  Local<Object> global_b = context_b->Global();
  Local<Object> global_c = context_c->Global();

  Local<String> security_token = Str("security_token");
  context_a->SetSecurityToken(security_token);
  context_b->SetSecurityToken(security_token);
  context_c->SetSecurityToken(security_token);

  global_a->Set(context_a, Str("b"), global_b).ToChecked();
  global_b->Set(context_b, Str("c"), global_c).ToChecked();

  // Test scenario 2: A -> B -> C, then the incumbent is C.
  Run(context_a, "funcA = function() { return b.funcB(); }");
  Run(context_b, "funcB = function() { return c.getIncumbentGlobal(); }");
  // Without BackupIncumbentScope.
  EXPECT_EQ(global_b, Run(context_a, "funcA()"));
  {
    // With BackupIncumbentScope.
    Context::BackupIncumbentScope backup_incumbent(context_a);
    EXPECT_EQ(global_b, Run(context_a, "funcA()"));
  }

  // Test scenario 2: A -> B -> C -> C, then the incumbent is C.
  Run(context_a, "funcA = function() { return b.funcB(); }");
  Run(context_b, "funcB = function() { return c.funcC(); }");
  Run(context_c, "funcC = function() { return getIncumbentGlobal(); }");
  // Without BackupIncumbentScope.
  EXPECT_EQ(global_c, Run(context_a, "funcA()"));
  {
    // With BackupIncumbentScope.
    Context::BackupIncumbentScope backup_incumbent(context_a);
    EXPECT_EQ(global_c, Run(context_a, "funcA()"));
  }
}

TEST_F(TestWithPlatform, IsolateCrashKeys) {
  i::CrashKeyStore crash_key_store;
  IsolateWrapper isolate_wrapper(kNoCounters);

  size_t expected_keys_count = 2;
  std::string main_isolate_address =
      crash_key_store.ValueForKey("v8_isolate_address");
  EXPECT_TRUE(main_isolate_address.starts_with("0x"));
  EXPECT_TRUE(crash_key_store.ValueForKey("v8_ro_space_firstpage_address")
                  .starts_with("0x"));

  if (isolate_wrapper.i_isolate()->heap()->code_space()->first_page()) {
    ++expected_keys_count;
    EXPECT_TRUE(crash_key_store.ValueForKey("v8_code_space_firstpage_address")
                    .starts_with("0x"));
  }
  EXPECT_EQ(expected_keys_count, crash_key_store.size());

  // A secondary Isolate must not overwrite the main Isolate's crash keys.
  {
    IsolateWrapper worker_isolate_wrapper(kNoCounters, false);
    EXPECT_EQ(main_isolate_address,
              crash_key_store.ValueForKey("v8_isolate_address"));
  }
}

TEST_F(IsolateTest, DebugTraceMinimal) {
  i::CrashKeyStore crash_key_store;
  HandleScope handle_scope(isolate());
  Local<FunctionTemplate> print_stack = FunctionTemplate::New(
      isolate(), [](const FunctionCallbackInfo<Value>& info) {
        internal::Isolate* i_isolate =
            reinterpret_cast<internal::Isolate*>(info.GetIsolate());
        i_isolate->ReportStackAsCrashKey();
      });

  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);
  context->Global()
      ->Set(context,
            String::NewFromUtf8(isolate(), "printStack").ToLocalChecked(),
            print_stack->GetFunction(context).ToLocalChecked())
      .Check();

  const char* script_src =
      "function f3() { return printStack(); }\n"
      "function f2() { return f3(); }\n"
      "function f1() { return f2(); }\n"
      "f1();";

  Local<String> source =
      String::NewFromUtf8(isolate(), script_src).ToLocalChecked();
  ScriptOrigin origin(
      String::NewFromUtf8(isolate(), "test.js").ToLocalChecked());
  Local<Script> script =
      Script::Compile(context, source, &origin).ToLocalChecked();
  script->Run(context).ToLocalChecked();

  EXPECT_TRUE(crash_key_store.HasKey("v8-oom-stack"));
  std::string output = crash_key_store.ValueForKey("v8-oom-stack");
  const char* expected_output =
      "f3 in test.js\n"
      "f2 in =\n"
      "f1 in =\n"
      "<none> in =:4:1\n"
      "$\n";
  EXPECT_EQ(output, expected_output);
}

TEST_F(IsolateTest, DebugTraceMinimalNonFlatCodeCacheSource) {
  if (!i::v8_flags.concurrent_cache_deserialization) GTEST_SKIP();
  FLAG_VALUE_SCOPE(compilation_cache, false);
  FLAG_VALUE_SCOPE(code_cache_source_hash_sha256, false);
  i::CrashKeyStore crash_key_store;
  HandleScope handle_scope(isolate());

  Local<FunctionTemplate> print_stack = FunctionTemplate::New(
      isolate(), [](const FunctionCallbackInfo<Value>& info) {
        internal::Isolate* i_isolate =
            reinterpret_cast<internal::Isolate*>(info.GetIsolate());
        i_isolate->ReportStackAsCrashKey();
      });

  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);
  context->Global()
      ->Set(context, String::NewFromUtf8Literal(isolate(), "printStack"),
            print_stack->GetFunction(context).ToLocalChecked())
      .Check();

  const char* part1 = "var padding = 123456;\n";
  const char* part2 = "printStack();\n";
  std::string full_src = std::string(part1) + part2;

  ScriptOrigin origin(String::NewFromUtf8Literal(isolate(), "test.js"));

  std::unique_ptr<ScriptCompiler::CachedData> cached_data;
  {
    Local<String> source =
        String::NewFromUtf8(isolate(), full_src.c_str()).ToLocalChecked();
    ScriptCompiler::Source script_source(source, origin);
    Local<Script> script =
        ScriptCompiler::Compile(context, &script_source).ToLocalChecked();
    cached_data.reset(
        ScriptCompiler::CreateCodeCache(script->GetUnboundScript()));
    ASSERT_NE(cached_data, nullptr);
  }

  // Deserialize off-thread so FinishOffThreadDeserialize attaches the
  // embedder-provided source via Script::SetSource in both debug and release
  // builds.
  class DeserializeThread final : public base::Thread {
   public:
    explicit DeserializeThread(ScriptCompiler::ConsumeCodeCacheTask* task)
        : Thread(Options("DeserializeThread")), task_(task) {}
    void Run() override { task_->Run(); }
    std::unique_ptr<ScriptCompiler::ConsumeCodeCacheTask> TakeTask() {
      return std::move(task_);
    }

   private:
    std::unique_ptr<ScriptCompiler::ConsumeCodeCacheTask> task_;
  };

  DeserializeThread deserialize_thread(ScriptCompiler::StartConsumingCodeCache(
      isolate(), std::make_unique<ScriptCompiler::CachedData>(
                     cached_data->data, cached_data->length,
                     ScriptCompiler::CachedData::BufferNotOwned)));
  ASSERT_TRUE(deserialize_thread.Start());
  i_isolate()->main_thread_local_heap()->ExecuteWhileParked(
      [&]() { deserialize_thread.Join(); });

  // Deserialize using an identical non-flat ConsString source.
  Local<String> cons_source = String::Concat(
      isolate(), String::NewFromUtf8(isolate(), part1).ToLocalChecked(),
      String::NewFromUtf8(isolate(), part2).ToLocalChecked());
  ASSERT_FALSE(Utils::OpenDirectHandle(*cons_source)->IsFlat());

  ScriptCompiler::Source cached_source(cons_source, origin,
                                       cached_data.release(),
                                       deserialize_thread.TakeTask().release());
  Local<Script> deserialized =
      ScriptCompiler::Compile(context, &cached_source,
                              ScriptCompiler::kConsumeCodeCache)
          .ToLocalChecked();
  ASSERT_FALSE(cached_source.GetCachedData()->rejected);

  deserialized->Run(context).ToLocalChecked();

  EXPECT_TRUE(crash_key_store.HasKey("v8-oom-stack"));
  EXPECT_EQ(crash_key_store.ValueForKey("v8-oom-stack"),
            "<none> in test.js:2:1\n$\n");
}

TEST_F(IsolateTest, DebugTraceMaxLength) {
  i::CrashKeyStore crash_key_store;
  HandleScope handle_scope(isolate());
  Local<FunctionTemplate> print_stack = FunctionTemplate::New(
      isolate(), [](const FunctionCallbackInfo<Value>& info) {
        internal::Isolate* i_isolate =
            reinterpret_cast<internal::Isolate*>(info.GetIsolate());
        i_isolate->ReportStackAsCrashKey();
      });

  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);
  context->Global()
      ->Set(context,
            String::NewFromUtf8(isolate(), "printStack").ToLocalChecked(),
            print_stack->GetFunction(context).ToLocalChecked())
      .Check();

  // Build a deep stack with long function names to exceed the 1024-byte cap.
  std::string script_src = "function leaf() { return printStack(); }\n";
  const int frame_count = 40;
  std::string callee = "leaf";
  for (int i = 0; i < frame_count; ++i) {
    std::string name = "fn_" + std::to_string(i) + std::string(60, 'a');
    script_src += "function " + name + "() { return " + callee + "(); }\n";
    callee = name;
  }
  script_src += callee + "();";

  Local<String> source =
      String::NewFromUtf8(isolate(), script_src.c_str()).ToLocalChecked();
  ScriptOrigin origin(
      String::NewFromUtf8(isolate(), "test.js").ToLocalChecked());
  Local<Script> script =
      Script::Compile(context, source, &origin).ToLocalChecked();
  script->Run(context).ToLocalChecked();

  EXPECT_TRUE(crash_key_store.HasKey("v8-oom-stack"));
  std::string output = crash_key_store.ValueForKey("v8-oom-stack");
  // The reported stack trace is only cut off between frames but not in the
  // middle, so we should exceed the 1024 bytes. However, limit this to at most
  // 100 bytes (60 bytes function name + some space for file name/etc.).
  // The full stack trace has over 3000 characters.
  static constexpr size_t kMaxLength = 1024u;
  EXPECT_LE(kMaxLength, output.size());
  EXPECT_LE(output.size(), kMaxLength + 100u);
}

namespace {

class WorkerCrashKeyThread final : public base::Thread {
 public:
  WorkerCrashKeyThread() : base::Thread(Options("WorkerCrashKeyThread")) {}

  void Run() override {
    EXPECT_TRUE(internal::V8::HasCrashKeyCallbacks());
    CrashKey key = internal::V8::AllocateCrashKey("v8-worker-crash-key",
                                                  CrashKeySize::Size64);
    EXPECT_NE(nullptr, key);
    internal::V8::SetCrashKey(key, "first-value");
    internal::V8::SetCrashKey(key, "updated-from-worker");
    internal::V8::AddCrashKey("v8-direct-crash-key", CrashKeySize::Size32,
                              "direct-value");
  }
};

}  // namespace

TEST_F(TestWithPlatform, CrashKeyCallbacksWorkerThread) {
  {
    i::CrashKeyStore crash_key_store;
    WorkerCrashKeyThread worker_thread;
    CHECK(worker_thread.Start());
    worker_thread.Join();

    EXPECT_TRUE(crash_key_store.HasKey("v8-worker-crash-key"));
    EXPECT_EQ("updated-from-worker",
              crash_key_store.ValueForKey("v8-worker-crash-key"));
    EXPECT_TRUE(crash_key_store.HasKey("v8-direct-crash-key"));
    EXPECT_EQ("direct-value",
              crash_key_store.ValueForKey("v8-direct-crash-key"));
  }
  EXPECT_FALSE(i::V8::HasCrashKeyCallbacks());
}

TEST_F(IsolateTest, IntentionalOomArrayFillCrashKey) {
  static int alloc_count = 0;
  static int set_count = 0;
  static int dummy_key = 0;
  V8::SetCrashKeyCallbacks(
      [](const char key[], CrashKeySize size) -> CrashKey {
        if (strcmp(key, "v8-oom-looks-intentional") != 0) return nullptr;
        EXPECT_EQ(CrashKeySize::Size32, size);
        ++alloc_count;
        return &dummy_key;
      },
      [](CrashKey key, std::string_view value) {
        EXPECT_EQ(&dummy_key, key);
        EXPECT_EQ("true", value);
        ++set_count;
      });

  HandleScope handle_scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

  const char* source_str =
      "const a = new Array(2 ** 32 - 1);\n"
      "Object.defineProperty(a, 0, { writable: false });\n"
      "for (let i = 0; i < 2; ++i) {\n"
      "  try {\n"
      "    a.fill(0);\n"
      "  } catch (e) {\n"
      "    if (!(e instanceof TypeError)) throw e;\n"
      "  }\n"
      "}\n";
  Local<String> source =
      String::NewFromUtf8(isolate(), source_str).ToLocalChecked();
  Local<Script> script = Script::Compile(context, source).ToLocalChecked();
  script->Run(context).ToLocalChecked();

  EXPECT_EQ(1, alloc_count);
  EXPECT_EQ(2, set_count);
  V8::SetCrashKeyCallbacks(nullptr, nullptr);
}
}  // namespace v8
