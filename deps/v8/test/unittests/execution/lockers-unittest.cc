// Copyright 2007-2011 the V8 project authors. All rights reserved.
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
//       copyright notice, this list of conditions and the following
//       disclaimer in the documentation and/or other materials provided
//       with the distribution.
//     * Neither the name of Google Inc. nor the names of its
//       contributors may be used to endorse or promote products derived
//       from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <limits.h>

#include <memory>
#include <vector>

#include "include/v8-extension.h"
#include "include/v8-fast-api-calls.h"
#include "include/v8-function.h"
#include "include/v8-locker.h"
#include "src/api/api.h"
#include "src/base/platform/platform.h"
#include "src/objects/objects-inl.h"
#include "src/sandbox/sandboxable-thread.h"
#include "src/strings/unicode-inl.h"
#include "test/common/flag-utils.h"
#include "test/unittests/api/api-test-utils.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {
namespace lockers_unittest {
namespace {

using LockersTest = ::v8::TestWithPlatform;

class DeoptimizeCodeThread : public v8::internal::SandboxableThread {
 public:
  DeoptimizeCodeThread(v8::Isolate* isolate, v8::Local<v8::Context> context,
                       const char* trigger)
      : SandboxableThread(Options("DeoptimizeCodeThread")),
        isolate_(isolate),
        context_(isolate, context),
        source_(trigger) {}

  void Run() override {
    v8::Locker locker(isolate_);
    isolate_->Enter();
    {
      v8::HandleScope handle_scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, context_);
      v8::Context::Scope context_scope(context);
      // This code triggers deoptimization of some function that will be
      // used in a different thread.
      CompileRun(source_);
    }
    isolate_->Exit();
  }

 private:
  v8::Isolate* isolate_;
  v8::Persistent<v8::Context> context_;
  // The code that triggers the deoptimization.
  const char* source_;
};

void UnlockForDeoptimization(const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  v8::Isolate* isolate = info.GetIsolate();
  // Gets the pointer to the thread that will trigger the deoptimization of the
  // code.
  DeoptimizeCodeThread* deoptimizer =
      reinterpret_cast<DeoptimizeCodeThread*>(isolate->GetData(0));
  {
    // Exits and unlocks the isolate.
    isolate->Exit();
    v8::Unlocker unlocker(isolate);
    // Starts the deoptimizing thread.
    CHECK(deoptimizer->Start());
    // Waits for deoptimization to finish.
    deoptimizer->Join();
  }
  // The deoptimizing thread has finished its work, and the isolate
  // will now be used by the current thread.
  isolate->Enter();
}

void UnlockForDeoptimizationIfReady(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  v8::Isolate* isolate = info.GetIsolate();
  bool* ready_to_deoptimize = reinterpret_cast<bool*>(isolate->GetData(1));
  if (*ready_to_deoptimize) {
    // The test should enter here only once, so put the flag back to false.
    *ready_to_deoptimize = false;
    // Gets the pointer to the thread that will trigger the deoptimization of
    // the code.
    DeoptimizeCodeThread* deoptimizer =
        reinterpret_cast<DeoptimizeCodeThread*>(isolate->GetData(0));
    {
      // Exits and unlocks the thread.
      isolate->Exit();
      v8::Unlocker unlocker(isolate);
      // Starts the thread that deoptimizes the function.
      CHECK(deoptimizer->Start());
      // Waits for the deoptimizing thread to finish.
      deoptimizer->Join();
    }
    // The deoptimizing thread has finished its work, and the isolate
    // will now be used by the current thread.
    isolate->Enter();
  }
}

TEST_F(LockersTest, LazyDeoptimizationMultithread) {
  FLAG_SCOPE(allow_natives_syntax);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    const char* trigger_deopt = "obj = { y: 0, x: 1 };";

    // We use the isolate to pass arguments to the UnlockForDeoptimization
    // function. Namely, we pass a pointer to the deoptimizing thread.
    DeoptimizeCodeThread deoptimize_thread(isolate, context, trigger_deopt);
    isolate->SetData(0, &deoptimize_thread);
    v8::Context::Scope context_scope(context);

    // Create the function templace for C++ code that is invoked from
    // JavaScript code.
    Local<v8::FunctionTemplate> fun_templ =
        v8::FunctionTemplate::New(isolate, UnlockForDeoptimization);
    Local<Function> fun = fun_templ->GetFunction(context).ToLocalChecked();
    CHECK(context->Global()
              ->Set(context, v8_str("unlock_for_deoptimization"), fun)
              .FromJust());

    // Optimizes a function f, which will be deoptimized in another
    // thread.
    CompileRun(
        "var b = false; var obj = { x: 1 };"
        "function f() { g(); return obj.x; }"
        "function g() { if (b) { unlock_for_deoptimization(); } }"
        "%NeverOptimizeFunction(g);"
        "%PrepareFunctionForOptimization(f);"
        "f(); f(); %OptimizeFunctionOnNextCall(f);"
        "f();");

    // Trigger the unlocking.
    Local<Value> v = CompileRun("b = true; f();");

    // Once the isolate has been unlocked, the thread will wait for the
    // other thread to finish its task. Once this happens, this thread
    // continues with its execution, that is, with the execution of the
    // function g, which then returns to f. The function f should have
    // also been deoptimized. If the replacement did not happen on this
    // thread's stack, then the test will fail here.
    CHECK(v->IsNumber());
    CHECK_EQ(1, static_cast<int>(v->NumberValue(context).FromJust()));
  }
  isolate->Dispose();
}

TEST_F(LockersTest, LazyDeoptimizationMultithreadWithNatives) {
  FLAG_SCOPE(allow_natives_syntax);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    const char* trigger_deopt = "%DeoptimizeFunction(f);";

    // We use the isolate to pass arguments to the UnlockForDeoptimization
    // function. Namely, we pass a pointer to the deoptimizing thread.
    DeoptimizeCodeThread deoptimize_thread(isolate, context, trigger_deopt);
    isolate->SetData(0, &deoptimize_thread);
    bool ready_to_deopt = false;
    isolate->SetData(1, &ready_to_deopt);
    v8::Context::Scope context_scope(context);

    // Create the function templace for C++ code that is invoked from
    // JavaScript code.
    Local<v8::FunctionTemplate> fun_templ =
        v8::FunctionTemplate::New(isolate, UnlockForDeoptimizationIfReady);
    Local<Function> fun = fun_templ->GetFunction(context).ToLocalChecked();
    CHECK(context->Global()
              ->Set(context, v8_str("unlock_for_deoptimization"), fun)
              .FromJust());

    // Optimizes a function f, which will be deoptimized in another
    // thread.
    CompileRun(
        "var obj = { x: 1 };"
        "function f() { g(); return obj.x;}"
        "function g() { "
        "  unlock_for_deoptimization(); }"
        "%NeverOptimizeFunction(g);"
        "%PrepareFunctionForOptimization(f);"
        "f(); f(); %OptimizeFunctionOnNextCall(f);");

    // Trigger the unlocking.
    ready_to_deopt = true;
    isolate->SetData(1, &ready_to_deopt);
    Local<Value> v = CompileRun("f();");

    // Once the isolate has been unlocked, the thread will wait for the
    // other thread to finish its task. Once this happens, this thread
    // continues with its execution, that is, with the execution of the
    // function g, which then returns to f. The function f should have
    // also been deoptimized. Otherwise, the test will fail here.
    CHECK(v->IsNumber());
    CHECK_EQ(1, static_cast<int>(v->NumberValue(context).FromJust()));
  }
  isolate->Dispose();
}

TEST_F(LockersTest, EagerDeoptimizationMultithread) {
  FLAG_SCOPE(allow_natives_syntax);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    const char* trigger_deopt = "f({y: 0, x: 1});";

    // We use the isolate to pass arguments to the UnlockForDeoptimization
    // function. Namely, we pass a pointer to the deoptimizing thread.
    DeoptimizeCodeThread deoptimize_thread(isolate, context, trigger_deopt);
    isolate->SetData(0, &deoptimize_thread);
    bool ready_to_deopt = false;
    isolate->SetData(1, &ready_to_deopt);
    v8::Context::Scope context_scope(context);

    // Create the function templace for C++ code that is invoked from
    // JavaScript code.
    Local<v8::FunctionTemplate> fun_templ =
        v8::FunctionTemplate::New(isolate, UnlockForDeoptimizationIfReady);
    Local<Function> fun = fun_templ->GetFunction(context).ToLocalChecked();
    CHECK(context->Global()
              ->Set(context, v8_str("unlock_for_deoptimization"), fun)
              .FromJust());

    // Optimizes a function f, which will be deoptimized by another thread.
    CompileRun(
        "function f(obj) { unlock_for_deoptimization(); return obj.x; }"
        "%PrepareFunctionForOptimization(f);"
        "f({x: 1}); f({x: 1});"
        "%OptimizeFunctionOnNextCall(f);"
        "f({x: 1});");

    // Trigger the unlocking.
    ready_to_deopt = true;
    isolate->SetData(1, &ready_to_deopt);
    Local<Value> v = CompileRun("f({x: 1});");

    // Once the isolate has been unlocked, the thread will wait for the
    // other thread to finish its task. Once this happens, this thread
    // continues with its execution, that is, with the execution of the
    // function g, which then returns to f. The function f should have
    // also been deoptimized. Otherwise, the test will fail here.
    CHECK(v->IsNumber());
    CHECK_EQ(1, static_cast<int>(v->NumberValue(context).FromJust()));
  }
  isolate->Dispose();
}

// Migrating an isolate
class KangarooThread : public v8::internal::SandboxableThread {
 public:
  KangarooThread(v8::Isolate* isolate, v8::Local<v8::Context> context)
      : SandboxableThread(Options("KangarooThread")),
        isolate_(isolate),
        context_(isolate, context) {}

  void Run() override {
    {
      v8::Locker locker(isolate_);
      v8::Isolate::Scope isolate_scope(isolate_);
      v8::HandleScope scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, context_);
      v8::Context::Scope context_scope(context);
      Local<Value> v = CompileRun("getValue()");
      CHECK(v->IsNumber());
      CHECK_EQ(30, static_cast<int>(v->NumberValue(context).FromJust()));
    }
    {
      v8::Locker locker(isolate_);
      v8::Isolate::Scope isolate_scope(isolate_);
      v8::HandleScope scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, context_);
      v8::Context::Scope context_scope(context);
      Local<Value> v = CompileRun("getValue()");
      CHECK(v->IsNumber());
      CHECK_EQ(30, static_cast<int>(v->NumberValue(context).FromJust()));
    }
    isolate_->Dispose();
  }

 private:
  v8::Isolate* isolate_;
  v8::Persistent<v8::Context> context_;
};

// Migrates an isolate from one thread to another
TEST_F(LockersTest, KangarooIsolates) {
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  std::unique_ptr<KangarooThread> thread1;
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    CompileRun("function getValue() { return 30; }");
    thread1.reset(new KangarooThread(isolate, context));
  }
  CHECK(thread1->Start());
  thread1->Join();
}

void CalcFibAndCheck(v8::Local<v8::Context> context) {
  Local<Value> v = CompileRun(
      "function fib(n) {"
      "  if (n <= 2) return 1;"
      "  return fib(n-1) + fib(n-2);"
      "}"
      "fib(10)");
  CHECK(v->IsNumber());
  CHECK_EQ(55, static_cast<int>(v->NumberValue(context).FromJust()));
}

class JoinableThread {
 public:
  explicit JoinableThread(const char* name)
      : name_(name), semaphore_(0), thread_(this) {}

  virtual ~JoinableThread() = default;
  JoinableThread(const JoinableThread&) = delete;
  JoinableThread& operator=(const JoinableThread&) = delete;

  void Start() { CHECK(thread_.Start()); }

  void Join() {
    semaphore_.Wait();
    thread_.Join();
  }

  virtual void Run() = 0;

 private:
  class ThreadWithSemaphore : public v8::internal::SandboxableThread {
   public:
    explicit ThreadWithSemaphore(JoinableThread* joinable_thread)
        : SandboxableThread(Options(joinable_thread->name_)),
          joinable_thread_(joinable_thread) {}

    void Run() override {
      joinable_thread_->Run();
      joinable_thread_->semaphore_.Signal();
    }

   private:
    JoinableThread* joinable_thread_;
  };

  const char* name_;
  v8::base::Semaphore semaphore_;
  ThreadWithSemaphore thread_;

  friend class ThreadWithSemaphore;
};

class IsolateLockingThreadWithLocalContext : public JoinableThread {
 public:
  explicit IsolateLockingThreadWithLocalContext(v8::Isolate* isolate)
      : JoinableThread("IsolateLockingThread"), isolate_(isolate) {}

  void Run() override {
    v8::Locker locker(isolate_);
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);
    LocalContext local_context(isolate_);
    CalcFibAndCheck(local_context.local());
  }

 private:
  v8::Isolate* isolate_;
};

void StartJoinAndDeleteThreads(const std::vector<JoinableThread*>& threads) {
  for (const auto& thread : threads) {
    thread->Start();
  }
  for (const auto& thread : threads) {
    thread->Join();
  }
  for (const auto& thread : threads) {
    delete thread;
  }
}

// Run many threads all locking on the same isolate
TEST_F(LockersTest, IsolateLockingStress) {
  const int kNThreads = 100;
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  for (int i = 0; i < kNThreads; i++) {
    threads.push_back(new IsolateLockingThreadWithLocalContext(isolate));
  }
  StartJoinAndDeleteThreads(threads);
  isolate->Dispose();
}

class IsolateNestedLockingThread : public JoinableThread {
 public:
  explicit IsolateNestedLockingThread(v8::Isolate* isolate)
      : JoinableThread("IsolateNestedLocking"), isolate_(isolate) {}
  void Run() override {
    v8::Locker lock(isolate_);
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);
    LocalContext local_context(isolate_);
    {
      v8::Locker another_lock(isolate_);
      CalcFibAndCheck(local_context.local());
    }
    {
      v8::Locker another_lock(isolate_);
      CalcFibAndCheck(local_context.local());
    }
  }

 private:
  v8::Isolate* isolate_;
};

// Run  many threads with nested locks
TEST_F(LockersTest, IsolateNestedLocking) {
  const int kNThreads = 100;
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  for (int i = 0; i < kNThreads; i++) {
    threads.push_back(new IsolateNestedLockingThread(isolate));
  }
  StartJoinAndDeleteThreads(threads);
  isolate->Dispose();
}

class SeparateIsolatesLocksNonexclusiveThread : public JoinableThread {
 public:
  SeparateIsolatesLocksNonexclusiveThread(v8::Isolate* isolate1,
                                          v8::Isolate* isolate2)
      : JoinableThread("SeparateIsolatesLocksNonexclusiveThread"),
        isolate1_(isolate1),
        isolate2_(isolate2) {}

  void Run() override {
    v8::Locker lock(isolate1_);
    v8::Isolate::Scope isolate_scope(isolate1_);
    v8::HandleScope handle_scope(isolate1_);
    LocalContext local_context(isolate1_);

    IsolateLockingThreadWithLocalContext threadB(isolate2_);
    threadB.Start();
    CalcFibAndCheck(local_context.local());
    threadB.Join();
  }

 private:
  v8::Isolate* isolate1_;
  v8::Isolate* isolate2_;
};

// Run parallel threads that lock and access different isolates in parallel
TEST_F(LockersTest, SeparateIsolatesLocksNonexclusive) {
#if V8_TARGET_ARCH_ARM || V8_TARGET_ARCH_S390X
  const int kNThreads = 50;
#else
  const int kNThreads = 100;
#endif
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate1 = v8::Isolate::New(create_params);
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  for (int i = 0; i < kNThreads; i++) {
    threads.push_back(
        new SeparateIsolatesLocksNonexclusiveThread(isolate1, isolate2));
  }
  StartJoinAndDeleteThreads(threads);
  isolate2->Dispose();
  isolate1->Dispose();
}

class LockIsolateAndCalculateFibSharedContextThread : public JoinableThread {
 public:
  explicit LockIsolateAndCalculateFibSharedContextThread(
      v8::Isolate* isolate, v8::Local<v8::Context> context)
      : JoinableThread("LockIsolateAndCalculateFibThread"),
        isolate_(isolate),
        context_(isolate, context) {}

  void Run() override {
    v8::Locker lock(isolate_);
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);
    v8::Local<v8::Context> context =
        v8::Local<v8::Context>::New(isolate_, context_);
    v8::Context::Scope context_scope(context);
    CalcFibAndCheck(context);
  }

 private:
  v8::Isolate* isolate_;
  v8::Persistent<v8::Context> context_;
};

class LockerUnlockerThread : public JoinableThread {
 public:
  explicit LockerUnlockerThread(v8::Isolate* isolate)
      : JoinableThread("LockerUnlockerThread"), isolate_(isolate) {}

  void Run() override {
    isolate_->DiscardThreadSpecificMetadata();  // No-op
    {
      v8::Locker lock(isolate_);
      v8::Isolate::Scope isolate_scope(isolate_);
      v8::HandleScope handle_scope(isolate_);
      v8::Local<v8::Context> context = v8::Context::New(isolate_);
      {
        v8::Context::Scope context_scope(context);
        CalcFibAndCheck(context);
      }
      {
        LockIsolateAndCalculateFibSharedContextThread thread(isolate_, context);
        isolate_->Exit();
        v8::Unlocker unlocker(isolate_);
        thread.Start();
        thread.Join();
      }
      isolate_->Enter();
      {
        v8::Context::Scope context_scope(context);
        CalcFibAndCheck(context);
      }
    }
    isolate_->DiscardThreadSpecificMetadata();
    isolate_->DiscardThreadSpecificMetadata();  // No-op
  }

 private:
  v8::Isolate* isolate_;
};

// Use unlocker inside of a Locker, multiple threads.
TEST_F(LockersTest, LockerUnlocker) {
#if V8_TARGET_ARCH_ARM || V8_TARGET_ARCH_S390X
  const int kNThreads = 50;
#else
  const int kNThreads = 100;
#endif
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  for (int i = 0; i < kNThreads; i++) {
    threads.push_back(new LockerUnlockerThread(isolate));
  }
  StartJoinAndDeleteThreads(threads);
  isolate->Dispose();
}

class LockTwiceAndUnlockThread : public JoinableThread {
 public:
  explicit LockTwiceAndUnlockThread(v8::Isolate* isolate)
      : JoinableThread("LockTwiceAndUnlockThread"), isolate_(isolate) {}

  void Run() override {
    v8::Locker lock(isolate_);
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);
    v8::Local<v8::Context> context = v8::Context::New(isolate_);
    {
      v8::Context::Scope context_scope(context);
      CalcFibAndCheck(context);
    }
    {
      v8::Locker second_lock(isolate_);
      {
        LockIsolateAndCalculateFibSharedContextThread thread(isolate_, context);
        isolate_->Exit();
        v8::Unlocker unlocker(isolate_);
        thread.Start();
        thread.Join();
      }
    }
    isolate_->Enter();
    {
      v8::Context::Scope context_scope(context);
      CalcFibAndCheck(context);
    }
  }

 private:
  v8::Isolate* isolate_;
};

// Use Unlocker inside two Lockers.
TEST_F(LockersTest, LockTwiceAndUnlock) {
#if V8_TARGET_ARCH_ARM || V8_TARGET_ARCH_S390X
  const int kNThreads = 50;
#else
  const int kNThreads = 100;
#endif
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  for (int i = 0; i < kNThreads; i++) {
    threads.push_back(new LockTwiceAndUnlockThread(isolate));
  }
  StartJoinAndDeleteThreads(threads);
  isolate->Dispose();
}

class LockAndUnlockDifferentIsolatesThread : public JoinableThread {
 public:
  LockAndUnlockDifferentIsolatesThread(v8::Isolate* isolate1,
                                       v8::Isolate* isolate2)
      : JoinableThread("LockAndUnlockDifferentIsolatesThread"),
        isolate1_(isolate1),
        isolate2_(isolate2) {}

  void Run() override {
    std::unique_ptr<LockIsolateAndCalculateFibSharedContextThread> thread;
    v8::Locker lock1(isolate1_);
    CHECK(v8::Locker::IsLocked(isolate1_));
    CHECK(!v8::Locker::IsLocked(isolate2_));
    {
      v8::Isolate::Scope isolate_scope(isolate1_);
      v8::HandleScope handle_scope(isolate1_);
      v8::Local<v8::Context> context1 = v8::Context::New(isolate1_);
      {
        v8::Context::Scope context_scope(context1);
        CalcFibAndCheck(context1);
      }
      thread.reset(new LockIsolateAndCalculateFibSharedContextThread(isolate1_,
                                                                     context1));
    }
    {
      v8::Unlocker unlock1(isolate1_);
      v8::Locker lock2(isolate2_);
      CHECK(!v8::Locker::IsLocked(isolate1_));
      CHECK(v8::Locker::IsLocked(isolate2_));
      v8::Isolate::Scope isolate_scope(isolate2_);
      v8::HandleScope handle_scope(isolate2_);
      v8::Local<v8::Context> context2 = v8::Context::New(isolate2_);
      {
        v8::Context::Scope context_scope(context2);
        CalcFibAndCheck(context2);
      }
      CHECK(!v8::Locker::IsLocked(isolate1_));
      CHECK(v8::Locker::IsLocked(isolate2_));
      v8::Context::Scope context_scope(context2);
      thread->Start();
      CalcFibAndCheck(context2);
      thread->Join();
    }
  }

 private:
  v8::Isolate* isolate1_;
  v8::Isolate* isolate2_;
};

// Lock two isolates and unlock one of them.
TEST_F(LockersTest, LockAndUnlockDifferentIsolates) {
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate1 = v8::Isolate::New(create_params);
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  LockAndUnlockDifferentIsolatesThread thread(isolate1, isolate2);
  thread.Start();
  thread.Join();
  isolate2->Dispose();
  isolate1->Dispose();
}

class LockUnlockLockThread : public JoinableThread {
 public:
  LockUnlockLockThread(v8::Isolate* isolate, v8::Isolate* other_isolate,
                       v8::Local<v8::Context> context)
      : JoinableThread("LockUnlockLockThread"),
        isolate_(isolate),
        other_isolate_(other_isolate),
        context_(isolate, context) {}

  void Run() override {
    v8::Locker lock1(isolate_);
    CHECK(v8::Locker::IsLocked(isolate_));
    CHECK(!v8::Locker::IsLocked(other_isolate_));
    {
      v8::Isolate::Scope isolate_scope(isolate_);
      v8::HandleScope handle_scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, context_);
      v8::Context::Scope context_scope(context);
      CalcFibAndCheck(context);
    }
    {
      v8::Unlocker unlock1(isolate_);
      CHECK(!v8::Locker::IsLocked(isolate_));
      CHECK(!v8::Locker::IsLocked(other_isolate_));
      {
        v8::Locker lock2(isolate_);
        v8::Isolate::Scope isolate_scope(isolate_);
        v8::HandleScope handle_scope(isolate_);
        CHECK(v8::Locker::IsLocked(isolate_));
        CHECK(!v8::Locker::IsLocked(other_isolate_));
        v8::Local<v8::Context> context =
            v8::Local<v8::Context>::New(isolate_, context_);
        v8::Context::Scope context_scope(context);
        CalcFibAndCheck(context);
      }
    }
  }

 private:
  v8::Isolate* isolate_;
  v8::Isolate* other_isolate_;
  v8::Persistent<v8::Context> context_;
};

// Locker inside an Unlocker inside a Locker.
TEST_F(LockersTest, LockUnlockLockMultithreaded) {
  const int kNThreads = 100;
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* other_isolate = v8::Isolate::New(create_params);
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  {
    v8::Isolate::Scope other_isolate_scope(other_isolate);
    {
      v8::Locker locker_(isolate);
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      for (int i = 0; i < kNThreads; i++) {
        threads.push_back(
            new LockUnlockLockThread(isolate, other_isolate, context));
      }
    }
    StartJoinAndDeleteThreads(threads);
  }
  isolate->Dispose();
  other_isolate->Dispose();
}

class LockUnlockLockDefaultIsolateThread : public JoinableThread {
 public:
  LockUnlockLockDefaultIsolateThread(v8::Isolate* isolate,
                                     v8::Local<v8::Context> context)
      : JoinableThread("LockUnlockLockDefaultIsolateThread"),
        isolate_(isolate),
        context_(isolate, context) {}

  void Run() override {
    v8::Locker lock1(isolate_);
    {
      v8::Isolate::Scope isolate_scope(isolate_);
      v8::HandleScope handle_scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, context_);
      v8::Context::Scope context_scope(context);
      CalcFibAndCheck(context);
    }
    {
      v8::Unlocker unlock1(isolate_);
      {
        v8::Locker lock2(isolate_);
        v8::Isolate::Scope isolate_scope(isolate_);
        v8::HandleScope handle_scope(isolate_);
        v8::Local<v8::Context> context =
            v8::Local<v8::Context>::New(isolate_, context_);
        v8::Context::Scope context_scope(context);
        CalcFibAndCheck(context);
      }
    }
  }

 private:
  v8::Isolate* isolate_;
  v8::Persistent<v8::Context> context_;
};

// Locker inside an Unlocker inside a Locker for default isolate.
TEST_F(LockersTest, LockUnlockLockDefaultIsolateMultithreaded) {
  const int kNThreads = 100;
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  // Enter and exit on the main thread before using v8::Locker so main-thread
  // PerIsolateThreadData and thread_id are initialized first.
  isolate->Enter();
  isolate->Exit();
  {
    v8::Locker locker_(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    Local<v8::Context> context = v8::Context::New(isolate);
    for (int i = 0; i < kNThreads; i++) {
      threads.push_back(
          new LockUnlockLockDefaultIsolateThread(isolate, context));
    }
  }
  StartJoinAndDeleteThreads(threads);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    EmptyMessageQueues(isolate);
  }
  isolate->Dispose();
}

TEST_F(LockersTest, Regress1433) {
  for (int i = 0; i < 10; i++) {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Locker lock(isolate);
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::String> source = v8_str("1+1");
      v8::Local<v8::Script> script =
          v8::Script::Compile(context, source).ToLocalChecked();
      v8::Local<v8::Value> result = script->Run(context).ToLocalChecked();
      v8::String::Utf8Value utf8(isolate, result);
    }
    isolate->Dispose();
  }
}

const char* kSimpleExtensionSource =
    "(function Foo() {"
    "  return 4;"
    "})() ";

class IsolateGenesisThread : public JoinableThread {
 public:
  IsolateGenesisThread(int count, const char* extension_names[])
      : JoinableThread("IsolateGenesisThread"),
        count_(count),
        extension_names_(extension_names) {}

  void Run() override {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::ExtensionConfiguration extensions(count_, extension_names_);
      v8::HandleScope handle_scope(isolate);
      v8::Context::New(isolate, &extensions);
    }
    isolate->Dispose();
  }

 private:
  int count_;
  const char** extension_names_;
};

// Test installing extensions in separate isolates concurrently.
// http://code.google.com/p/v8/issues/detail?id=1821
TEST_F(LockersTest, ExtensionsRegistration) {
#if V8_TARGET_ARCH_ARM
  const int kNThreads = 10;
#else
  const int kNThreads = 40;
#endif
  const char* extension_names[] = {"test0", "test1", "test2", "test3",
                                   "test4", "test5", "test6", "test7"};
  for (const char* name : extension_names) {
    v8::RegisterExtension(
        std::make_unique<v8::Extension>(name, kSimpleExtensionSource));
  }
  std::vector<JoinableThread*> threads;
  threads.reserve(kNThreads);
  for (int i = 0; i < kNThreads; i++) {
    threads.push_back(new IsolateGenesisThread(8, extension_names));
  }
  StartJoinAndDeleteThreads(threads);
}

#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)

struct FastApiGCTestState {
  int fast_call_count = 0;
  v8::Persistent<v8::Context> context;
  v8::Persistent<v8::Function> work_fn;
};

void FastGCCallback(v8::Local<v8::Value> receiver,
                    v8::FastApiCallbackOptions& options) {
  auto* state =
      reinterpret_cast<FastApiGCTestState*>(options.isolate->GetData(0));
  state->fast_call_count++;
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(options.isolate);
  i::InvokeMinorGC(i_isolate);
  i::InvokeAtomicMajorGC(i_isolate);
}

void SlowGCCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(info.GetIsolate());
  i::InvokeMinorGC(i_isolate);
}

class RunFunctionOnThread : public v8::internal::SandboxableThread {
 public:
  RunFunctionOnThread(v8::Isolate* isolate, FastApiGCTestState* state)
      : SandboxableThread(Options("RunFunctionOnThread")),
        isolate_(isolate),
        state_(state) {}

  void Run() override {
    v8::Locker locker(isolate_);
    isolate_->Enter();
    {
      v8::HandleScope scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, state_->context);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::Function> fn =
          v8::Local<v8::Function>::New(isolate_, state_->work_fn);
      fn->Call(context, context->Global(), 0, nullptr).ToLocalChecked();
    }
    isolate_->Exit();
  }

 private:
  v8::Isolate* isolate_;
  FastApiGCTestState* state_;
};

void RunWorkOnOtherThread(const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  v8::Isolate* isolate = info.GetIsolate();
  auto* state = reinterpret_cast<FastApiGCTestState*>(isolate->GetData(0));
  RunFunctionOnThread worker(isolate, state);
  {
    isolate->Exit();
    v8::Unlocker unlocker(isolate);
    CHECK(worker.Start());
    worker.Join();
  }
  isolate->Enter();
}

// Regression test for crbug.com/590515861: GC triggered from a fast API call
// must still visit the stacks of archived threads rather than walking the
// current thread's fast-call stack again.
TEST_F(LockersTest, GCInFastApiCallWithArchivedThread) {
  if (v8_flags.jitless || v8_flags.disable_optimizing_compilers) return;

  FLAG_SCOPE(allow_natives_syntax);
  FLAG_SCOPE(turbofan);
  FLAG_SCOPE(turbo_fast_api_calls);
#ifdef V8_ENABLE_MAGLEV
  FLAG_VALUE_SCOPE(optimize_on_next_call_optimizes_to_maglev, false);
  FLAG_VALUE_SCOPE(maglev_as_top_tier, false);
#endif
  FLAG_VALUE_SCOPE(turbolev, false);
  FLAG_VALUE_SCOPE(turbolev_future, false);
  FLAG_VALUE_SCOPE(force_slow_path, false);
  FLAG_VALUE_SCOPE(deopt_every_n_times, 0);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);

    FastApiGCTestState state;
    state.context.Reset(isolate, context);
    isolate->SetData(0, &state);

    v8::CFunction fast_gc = v8::CFunction::Make(FastGCCallback);
    v8::Local<v8::FunctionTemplate> fast_gc_tmpl = v8::FunctionTemplate::New(
        isolate, SlowGCCallback, v8::Local<v8::Value>(),
        v8::Local<v8::Signature>(), 0, v8::ConstructorBehavior::kThrow,
        v8::SideEffectType::kHasSideEffect, &fast_gc);
    CHECK(context->Global()
              ->Set(context, v8_str("fast_gc"),
                    fast_gc_tmpl->GetFunction(context).ToLocalChecked())
              .FromJust());

    v8::Local<v8::FunctionTemplate> run_on_thread_tmpl =
        v8::FunctionTemplate::New(isolate, RunWorkOnOtherThread);
    CHECK(context->Global()
              ->Set(context, v8_str("run_on_thread"),
                    run_on_thread_tmpl->GetFunction(context).ToLocalChecked())
              .FromJust());

    CompileRun(
        "function work() { fast_gc(); }"
        "%PrepareFunctionForOptimization(work);"
        "work(); work();"
        "%OptimizeFunctionOnNextCall(work);"
        "work();");
    CHECK_EQ(1, state.fast_call_count);

    v8::Local<v8::Function> work_fn = context->Global()
                                          ->Get(context, v8_str("work"))
                                          .ToLocalChecked()
                                          .As<v8::Function>();
    state.work_fn.Reset(isolate, work_fn);

    v8::TryCatch try_catch(isolate);
    CompileRun(
        "function makeObj(round) {"
        "  return {round: round, list: [round, round + 1], name: 'r' + round};"
        "}"
        "%NeverOptimizeFunction(makeObj);"
        "function hold(round) {"
        "  const o = makeObj(round);"
        "  run_on_thread();"
        "  if (o.round !== round || o.list[1] !== round + 1 ||"
        "      o.name !== 'r' + round) {"
        "    throw new Error('stale object in round ' + round);"
        "  }"
        "}"
        "for (let i = 0; i < 5; i++) hold(i);");
    CHECK(!try_catch.HasCaught());
    CHECK_EQ(6, state.fast_call_count);

    state.work_fn.Reset();
    state.context.Reset();
  }
  isolate->Dispose();
}

struct FastApiUnlockTestState {
  bool should_unlock = false;
  int fast_unlock_count = 0;
  int worker_fast_call_count = 0;
  v8::Persistent<v8::Context> context;
};

void FastWorkerCallback(v8::Local<v8::Value> receiver,
                        v8::FastApiCallbackOptions& options) {
  auto* state =
      reinterpret_cast<FastApiUnlockTestState*>(options.isolate->GetData(0));
  state->worker_fast_call_count++;
}

void SlowWorkerCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
}

class WorkerDuringFastUnlockThread : public v8::internal::SandboxableThread {
 public:
  WorkerDuringFastUnlockThread(v8::Isolate* isolate,
                               FastApiUnlockTestState* state)
      : SandboxableThread(Options("WorkerDuringFastUnlockThread")),
        isolate_(isolate),
        state_(state) {}

  void Run() override {
    v8::Locker locker(isolate_);
    isolate_->Enter();
    {
      v8::HandleScope scope(isolate_);
      v8::Local<v8::Context> context =
          v8::Local<v8::Context>::New(isolate_, state_->context);
      v8::Context::Scope context_scope(context);

      // Run a fast API call on this thread to verify it does not overwrite
      // the archived thread's saved fast-call state.
      CompileRun("worker_work();");

      // Trigger minor and major GC while the main thread is archived inside a
      // fast API call.
      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate_);
      i::InvokeMinorGC(i_isolate);
      i::InvokeAtomicMajorGC(i_isolate);

      // Lazily deoptimize the archived main thread's fast-call caller frame.
      CompileRun("global_obj = { y: 0, x: 2 }; %DeoptimizeFunction(hold);");
    }
    isolate_->Exit();
  }

 private:
  v8::Isolate* isolate_;
  FastApiUnlockTestState* state_;
};

void FastUnlockCallback(v8::Local<v8::Value> receiver,
                        v8::FastApiCallbackOptions& options) {
  auto* state =
      reinterpret_cast<FastApiUnlockTestState*>(options.isolate->GetData(0));
  state->fast_unlock_count++;
  if (!state->should_unlock) return;
  state->should_unlock = false;

  WorkerDuringFastUnlockThread worker(options.isolate, state);
  {
    options.isolate->Exit();
    v8::Unlocker unlocker(options.isolate);
    CHECK(worker.Start());
    worker.Join();
  }
  options.isolate->Enter();
}

void SlowUnlockCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
}

// Test unlocking the isolate directly from inside a fast API callback while
// another thread runs a fast API call, triggers GC, and lazily deoptimizes the
// archived thread's caller frame.
TEST_F(LockersTest, UnlockerInFastApiCallWithGCAndDeopt) {
  if (v8_flags.jitless || v8_flags.disable_optimizing_compilers) return;

  FLAG_SCOPE(allow_natives_syntax);
  FLAG_SCOPE(turbofan);
  FLAG_SCOPE(turbo_fast_api_calls);
#ifdef V8_ENABLE_MAGLEV
  FLAG_VALUE_SCOPE(optimize_on_next_call_optimizes_to_maglev, false);
  FLAG_VALUE_SCOPE(maglev_as_top_tier, false);
#endif
  FLAG_VALUE_SCOPE(turbolev, false);
  FLAG_VALUE_SCOPE(turbolev_future, false);
  FLAG_VALUE_SCOPE(force_slow_path, false);
  FLAG_VALUE_SCOPE(deopt_every_n_times, 0);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);

    FastApiUnlockTestState state;
    state.context.Reset(isolate, context);
    isolate->SetData(0, &state);

    v8::CFunction fast_worker = v8::CFunction::Make(FastWorkerCallback);
    v8::Local<v8::FunctionTemplate> worker_tmpl = v8::FunctionTemplate::New(
        isolate, SlowWorkerCallback, v8::Local<v8::Value>(),
        v8::Local<v8::Signature>(), 0, v8::ConstructorBehavior::kThrow,
        v8::SideEffectType::kHasSideEffect, &fast_worker);
    CHECK(context->Global()
              ->Set(context, v8_str("worker_fast_call"),
                    worker_tmpl->GetFunction(context).ToLocalChecked())
              .FromJust());

    v8::CFunction fast_unlock = v8::CFunction::Make(FastUnlockCallback);
    v8::Local<v8::FunctionTemplate> unlock_tmpl = v8::FunctionTemplate::New(
        isolate, SlowUnlockCallback, v8::Local<v8::Value>(),
        v8::Local<v8::Signature>(), 0, v8::ConstructorBehavior::kThrow,
        v8::SideEffectType::kHasSideEffect, &fast_unlock);
    CHECK(context->Global()
              ->Set(context, v8_str("fast_unlock"),
                    unlock_tmpl->GetFunction(context).ToLocalChecked())
              .FromJust());

    CompileRun(
        "var global_obj = { x: 1 };"
        "function makeObj(round) {"
        "  return {round: round, list: [round, round + 1], name: 'r' + round};"
        "}"
        "%NeverOptimizeFunction(makeObj);"
        "function worker_work() { worker_fast_call(); }"
        "%PrepareFunctionForOptimization(worker_work);"
        "worker_work(); worker_work();"
        "%OptimizeFunctionOnNextCall(worker_work);"
        "worker_work();"
        "function hold(round) {"
        "  const o = makeObj(round);"
        "  fast_unlock();"
        "  if (o.round !== round || o.list[1] !== round + 1 ||"
        "      o.name !== 'r' + round) {"
        "    throw new Error('stale object in round ' + round);"
        "  }"
        "  return global_obj.x;"
        "}"
        "%PrepareFunctionForOptimization(hold);"
        "hold(1); hold(2);"
        "%OptimizeFunctionOnNextCall(hold);"
        "hold(3);");
    CHECK_EQ(1, state.worker_fast_call_count);
    CHECK_EQ(1, state.fast_unlock_count);

    state.should_unlock = true;
    v8::TryCatch try_catch(isolate);
    v8::Local<v8::Value> result = CompileRun("hold(4);");
    CHECK(!try_catch.HasCaught());
    CHECK_EQ(2, result->Int32Value(context).FromJust());
    CHECK_EQ(2, state.worker_fast_call_count);
    CHECK_EQ(2, state.fast_unlock_count);

    state.context.Reset();
  }
  isolate->Dispose();
}

#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)

}  // namespace
}  // namespace lockers_unittest
}  // namespace internal
}  // namespace v8
