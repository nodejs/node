// Copyright 2009 the V8 project authors. All rights reserved.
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

#include <span>

#include "include/cppgc/allocation.h"
#include "include/libplatform/libplatform.h"
#include "include/v8-callbacks.h"
#include "include/v8-data.h"
#include "include/v8-external.h"
#include "include/v8-function.h"
#include "include/v8-locker.h"
#include "include/v8-promise.h"
#include "include/v8-template.h"
#include "src/api/api-inl.h"
#include "src/base/platform/platform.h"
#include "src/debug/debug-interface.h"
#include "src/execution/interrupts-scope.h"
#include "src/execution/isolate.h"
#include "src/init/v8.h"
#include "src/objects/objects-inl.h"
#include "test/unittests/test-utils.h"
#include "testing/gmock-support.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {

base::Semaphore* semaphore = nullptr;

class TerminatorThread : public base::Thread {
 public:
  explicit TerminatorThread(i::Isolate* isolate)
      : Thread(Options("TerminatorThread")),
        isolate_(reinterpret_cast<Isolate*>(isolate)) {}
  void Run() override {
    semaphore->Wait();
    // We need this because IsExecutionTerminating accesses the main pointer
    // cage base through ReadOnlyRoots::address_at.
    i::PtrComprCageAccessScope ptr_compr_cage_access_scope(
        reinterpret_cast<i::Isolate*>(isolate_));
    CHECK(!isolate_->IsExecutionTerminating());
    isolate_->TerminateExecution();
  }

 private:
  Isolate* isolate_;
};

void Signal(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  semaphore->Signal();
}

static MaybeLocal<Value> CompileRun(Local<Context> context,
                                    Local<String> source) {
  Local<Script> script = Script::Compile(context, source).ToLocalChecked();
  return script->Run(context);
}

static MaybeLocal<Value> CompileRun(Local<Context> context,
                                    const char* source) {
  return CompileRun(
      context,
      String::NewFromUtf8(Isolate::GetCurrent(), source).ToLocalChecked());
}

void DoLoop(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  TryCatch try_catch(info.GetIsolate());
  CHECK(!info.GetIsolate()->IsExecutionTerminating());
  MaybeLocal<Value> result = CompileRun(info.GetIsolate()->GetCurrentContext(),
                                        "function f() {"
                                        "  var term = true;"
                                        "  try {"
                                        "    while(true) {"
                                        "      if (term) terminate();"
                                        "      term = false;"
                                        "    }"
                                        "    fail();"
                                        "  } catch(e) {"
                                        "    fail();"
                                        "  }"
                                        "}"
                                        "f()");
  CHECK(result.IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(try_catch.Exception()->IsNull());
  CHECK(try_catch.Message().IsEmpty());
  CHECK(!try_catch.CanContinue());
  CHECK(info.GetIsolate()->IsExecutionTerminating());
}

void Fail(const FunctionCallbackInfo<Value>& info) { UNREACHABLE(); }

void Loop(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  CHECK(!info.GetIsolate()->IsExecutionTerminating());
  MaybeLocal<Value> result =
      CompileRun(info.GetIsolate()->GetCurrentContext(),
                 "try { doloop(); fail(); } catch(e) { fail(); }");
  CHECK(result.IsEmpty());
  CHECK(info.GetIsolate()->IsExecutionTerminating());
}

void TerminateCurrentThread(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  CHECK(!info.GetIsolate()->IsExecutionTerminating());
  info.GetIsolate()->TerminateExecution();
}

class ThreadTerminationTest : public TestWithIsolate {
 public:
  void TestTerminatingFromOtherThread(const char* source) {
    semaphore = new base::Semaphore(0);
    TerminatorThread thread(i_isolate());
    CHECK(thread.Start());

    HandleScope scope(isolate());
    Local<ObjectTemplate> global =
        CreateGlobalTemplate(isolate(), Signal, DoLoop);
    Local<Context> context = Context::New(isolate(), nullptr, global);
    Context::Scope context_scope(context);
    CHECK(!isolate()->IsExecutionTerminating());
    MaybeLocal<Value> result = TryRunJS(source);
    CHECK(result.IsEmpty());
    thread.Join();
    delete semaphore;
    semaphore = nullptr;
  }

  void TestTerminatingFromCurrentThread(const char* source) {
    HandleScope scope(isolate());
    Local<ObjectTemplate> global =
        CreateGlobalTemplate(isolate(), TerminateCurrentThread, DoLoop);
    Local<Context> context = Context::New(isolate(), nullptr, global);
    Context::Scope context_scope(context);
    CHECK(!isolate()->IsExecutionTerminating());
    MaybeLocal<Value> result = TryRunJS(source);
    CHECK(result.IsEmpty());
  }

  Local<ObjectTemplate> CreateGlobalTemplate(Isolate* isolate,
                                             FunctionCallback terminate,
                                             FunctionCallback doloop) {
    Local<ObjectTemplate> global = ObjectTemplate::New(isolate);
    global->Set(NewString("terminate"),
                FunctionTemplate::New(isolate, terminate));
    global->Set(NewString("fail"), FunctionTemplate::New(isolate, Fail));
    global->Set(NewString("loop"), FunctionTemplate::New(isolate, Loop));
    global->Set(NewString("doloop"), FunctionTemplate::New(isolate, doloop));
    return global;
  }
};

void DoLoopNoCall(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  TryCatch try_catch(info.GetIsolate());
  CHECK(!info.GetIsolate()->IsExecutionTerminating());
  MaybeLocal<Value> result = CompileRun(info.GetIsolate()->GetCurrentContext(),
                                        "var term = true;"
                                        "while(true) {"
                                        "  if (term) terminate();"
                                        "  term = false;"
                                        "}");
  CHECK(result.IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(try_catch.Exception()->IsNull());
  CHECK(try_catch.Message().IsEmpty());
  CHECK(!try_catch.CanContinue());
  CHECK(info.GetIsolate()->IsExecutionTerminating());
}

// Test that a single thread of JavaScript execution can terminate
// itself.
TEST_F(ThreadTerminationTest, TerminateOnlyV8ThreadFromThreadItself) {
  HandleScope scope(isolate());
  Local<ObjectTemplate> global =
      CreateGlobalTemplate(isolate(), TerminateCurrentThread, DoLoop);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  CHECK(!isolate()->IsExecutionTerminating());
  // Run a loop that will be infinite if thread termination does not work.
  MaybeLocal<Value> result =
      TryRunJS("try { loop(); fail(); } catch(e) { fail(); }");
  CHECK(result.IsEmpty());
  // Test that we can run the code again after thread termination.
  CHECK(!isolate()->IsExecutionTerminating());
  result = TryRunJS("try { loop(); fail(); } catch(e) { fail(); }");
  CHECK(result.IsEmpty());
}

// Test that a single thread of JavaScript execution can terminate
// itself in a loop that performs no calls.
TEST_F(ThreadTerminationTest, TerminateOnlyV8ThreadFromThreadItselfNoLoop) {
  HandleScope scope(isolate());
  Local<ObjectTemplate> global =
      CreateGlobalTemplate(isolate(), TerminateCurrentThread, DoLoopNoCall);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  CHECK(!isolate()->IsExecutionTerminating());
  // Run a loop that will be infinite if thread termination does not work.
  static const char* source = "try { loop(); fail(); } catch(e) { fail(); }";
  MaybeLocal<Value> result = TryRunJS(source);
  CHECK(result.IsEmpty());
  CHECK(!isolate()->IsExecutionTerminating());
  // Test that we can run the code again after thread termination.
  result = TryRunJS(source);
  CHECK(result.IsEmpty());
}

// Test that a single thread of JavaScript execution can be terminated
// from the side by another thread.
TEST_F(ThreadTerminationTest, TerminateOnlyV8ThreadFromOtherThread) {
  // Run a loop that will be infinite if thread termination does not work.
  TestTerminatingFromOtherThread(
      "try { loop(); fail(); } catch(e) { fail(); }");
}

// Test that execution can be terminated from within JSON.stringify.
TEST_F(ThreadTerminationTest, TerminateJsonStringify) {
  TestTerminatingFromCurrentThread(
      "var x = [];"
      "x[2**31]=1;"
      "terminate();"
      "JSON.stringify(x);"
      "fail();");
}

TEST_F(ThreadTerminationTest, TerminateBigIntMultiplication) {
  TestTerminatingFromCurrentThread(
      "terminate();"
      "var a = 5n ** 555555n;"
      "var b = 3n ** 3333333n;"
      "a * b;"
      "fail();");
}

TEST_F(ThreadTerminationTest, TerminateOptimizedBigIntMultiplication) {
  i::v8_flags.allow_natives_syntax.Set(true);
  TestTerminatingFromCurrentThread(
      "function foo(a, b) { return a * b; }"
      "%PrepareFunctionForOptimization(foo);"
      "foo(1n, 2n);"
      "foo(1n, 2n);"
      "%OptimizeFunctionOnNextCall(foo);"
      "foo(1n, 2n);"
      "var a = 5n ** 555555n;"
      "var b = 3n ** 3333333n;"
      "terminate();"
      "foo(a, b);"
      "fail();");
}

TEST_F(ThreadTerminationTest, TerminateBigIntDivision) {
  TestTerminatingFromCurrentThread(
      "var a = 2n ** 2222222n;"
      "var b = 3n ** 333333n;"
      "terminate();"
      "a / b;"
      "fail();");
}

TEST_F(ThreadTerminationTest, TerminateOptimizedBigIntDivision) {
  i::v8_flags.allow_natives_syntax.Set(true);
  TestTerminatingFromCurrentThread(
      "function foo(a, b) { return a / b; }"
      "%PrepareFunctionForOptimization(foo);"
      "foo(3n, 2n);"
      "foo(3n, 2n);"
      "%OptimizeFunctionOnNextCall(foo);"
      "foo(3n, 2n);"
      "var a = 2n ** 2222222n;"
      "var b = 3n ** 333333n;"
      "terminate();"
      "foo(a, b);"
      "fail();");
}

TEST_F(ThreadTerminationTest, TerminateBigIntToString) {
  TestTerminatingFromCurrentThread(
      "var a = 2n ** 2222222n;"
      "terminate();"
      "a.toString();"
      "fail();");
}

TEST_F(ThreadTerminationTest, TerminateBigIntFromString) {
  TestTerminatingFromCurrentThread(
      "var a = '12344567890'.repeat(100000);\n"
      "terminate();\n"
      "BigInt(a);\n"
      "fail();\n");
}

TEST_F(ThreadTerminationTest, TerminateGetBigIntDescription) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

  Local<Value> val = RunJS("1n << (64n * 20000n)");
  CHECK(val->IsBigInt());
  Local<BigInt> bigint = val.As<BigInt>();
  CHECK(!i_isolate()->has_exception());

  isolate()->TerminateExecution();

  Local<String> desc = debug::GetBigIntDescription(isolate(), bigint);
  CHECK(!desc.IsEmpty());
  CHECK_GT(desc->Length(), 0);
  CHECK(!i_isolate()->has_exception());

  // Subsequent JS execution must be terminated, proving termination was
  // preserved.
  {
    TryCatch try_catch(isolate());
    MaybeLocal<Value> res = TryRunJS("1 + 1");
    CHECK(res.IsEmpty());
    CHECK(try_catch.HasTerminated());
    // Cancel termination for cleanup and value verification.
    isolate()->CancelTerminateExecution();
  }

  CHECK(!isolate()->IsExecutionTerminating());
  CHECK(!i_isolate()->has_exception());

  // Verify that the description matches the BigInt value.
  context->Global()->Set(context, NewString("bigint"), bigint).Check();
  context->Global()->Set(context, NewString("desc"), desc).Check();
  Local<Value> check = RunJS("desc === '0x' + bigint.toString(16) + 'n'");
  CHECK(check->IsTrue());
  Local<Value> parsed = RunJS("BigInt(desc.slice(0, -1)) === bigint");
  CHECK(parsed->IsTrue());

  val = RunJS("-(1n << (64n * 20000n))");
  CHECK(val->IsBigInt());
  bigint = val.As<BigInt>();
  isolate()->TerminateExecution();
  desc = debug::GetBigIntDescription(isolate(), bigint);
  CHECK(!desc.IsEmpty());
  CHECK(!i_isolate()->has_exception());
  isolate()->CancelTerminateExecution();
  context->Global()->Set(context, NewString("bigint"), bigint).Check();
  context->Global()->Set(context, NewString("desc"), desc).Check();
  check = RunJS("desc === '-0x' + (-bigint).toString(16) + 'n'");
  CHECK(check->IsTrue());
  parsed = RunJS("-BigInt(desc.slice(1, -1)) === bigint");
  CHECK(parsed->IsTrue());

  // When an external TryCatch is active during an interrupted
  // GetBigIntDescription call, it should not be left in a terminated state,
  // while subsequent JS execution should still terminate.
  {
    TryCatch try_catch(isolate());
    isolate()->TerminateExecution();
    desc = debug::GetBigIntDescription(isolate(), bigint);
    CHECK(!desc.IsEmpty());
    CHECK(!i_isolate()->has_exception());
    CHECK(!try_catch.HasTerminated());
    CHECK(!try_catch.HasCaught());
    CHECK(try_catch.CanContinue());

    MaybeLocal<Value> res = TryRunJS("1 + 1");
    CHECK(res.IsEmpty());
    CHECK(try_catch.HasTerminated());
    isolate()->CancelTerminateExecution();
  }
}

TEST_F(ThreadTerminationTest, TerminateGetBigIntStringValue) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

  Local<Value> val = RunJS("1n << (64n * 20000n)");
  CHECK(val->IsBigInt());
  Local<BigInt> bigint = val.As<BigInt>();
  CHECK(!i_isolate()->has_exception());

  isolate()->TerminateExecution();

  Local<String> str = debug::GetBigIntStringValue(isolate(), bigint);
  CHECK(!str.IsEmpty());
  CHECK_GT(str->Length(), 0);
  CHECK(!i_isolate()->has_exception());

  // Subsequent JS execution must be terminated, proving termination was
  // preserved.
  {
    TryCatch try_catch(isolate());
    MaybeLocal<Value> res = TryRunJS("1 + 1");
    CHECK(res.IsEmpty());
    CHECK(try_catch.HasTerminated());
    // Cancel termination for cleanup and value verification.
    isolate()->CancelTerminateExecution();
  }

  CHECK(!isolate()->IsExecutionTerminating());
  CHECK(!i_isolate()->has_exception());

  // Verify that the string value matches the BigInt value.
  context->Global()->Set(context, NewString("bigint"), bigint).Check();
  context->Global()->Set(context, NewString("str"), str).Check();
  Local<Value> check = RunJS("str === '0x' + bigint.toString(16)");
  CHECK(check->IsTrue());
  Local<Value> parsed = RunJS("BigInt(str) === bigint");
  CHECK(parsed->IsTrue());

  val = RunJS("-(1n << (64n * 20000n))");
  CHECK(val->IsBigInt());
  bigint = val.As<BigInt>();
  isolate()->TerminateExecution();
  str = debug::GetBigIntStringValue(isolate(), bigint);
  CHECK(!str.IsEmpty());
  CHECK(!i_isolate()->has_exception());
  isolate()->CancelTerminateExecution();
  context->Global()->Set(context, NewString("bigint"), bigint).Check();
  context->Global()->Set(context, NewString("str"), str).Check();
  check = RunJS("str === '-0x' + (-bigint).toString(16)");
  CHECK(check->IsTrue());
  parsed = RunJS("-BigInt(str.slice(1)) === bigint");
  CHECK(parsed->IsTrue());
}

void LoopGetProperty(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  TryCatch try_catch(info.GetIsolate());
  CHECK(!info.GetIsolate()->IsExecutionTerminating());
  MaybeLocal<Value> result =
      CompileRun(info.GetIsolate()->GetCurrentContext(),
                 "function f() {"
                 "  try {"
                 "    while(true) {"
                 "      terminate_or_return_object().x;"
                 "    }"
                 "    fail();"
                 "  } catch(e) {"
                 "    (function() {})();"  // trigger stack check.
                 "    fail();"
                 "  }"
                 "}"
                 "f()");
  CHECK(result.IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(try_catch.Exception()->IsNull());
  CHECK(try_catch.Message().IsEmpty());
  CHECK(!try_catch.CanContinue());
  CHECK(info.GetIsolate()->IsExecutionTerminating());
}

int call_count = 0;

void TerminateOrReturnObject(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  if (++call_count == 10) {
    CHECK(!info.GetIsolate()->IsExecutionTerminating());
    info.GetIsolate()->TerminateExecution();
    return;
  }
  Local<Object> result = Object::New(info.GetIsolate());
  Local<Context> context = info.GetIsolate()->GetCurrentContext();
  Maybe<bool> val = result->Set(
      context, String::NewFromUtf8(info.GetIsolate(), "x").ToLocalChecked(),
      Integer::New(info.GetIsolate(), 42));
  CHECK(val.FromJust());
  info.GetReturnValue().Set(result);
}

// Test that we correctly handle termination exceptions if they are
// triggered by the creation of error objects in connection with ICs.
TEST_F(ThreadTerminationTest, TerminateLoadICException) {
  HandleScope scope(isolate());
  Local<ObjectTemplate> global = ObjectTemplate::New(isolate());
  global->Set(NewString("terminate_or_return_object"),
              FunctionTemplate::New(isolate(), TerminateOrReturnObject));
  global->Set(NewString("fail"), FunctionTemplate::New(isolate(), Fail));
  global->Set(NewString("loop"),
              FunctionTemplate::New(isolate(), LoopGetProperty));

  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  CHECK(!isolate()->IsExecutionTerminating());
  // Run a loop that will be infinite if thread termination does not work.
  static const char* source = "try { loop(); fail(); } catch(e) { fail(); }";
  call_count = 0;
  MaybeLocal<Value> result = CompileRun(isolate()->GetCurrentContext(), source);
  CHECK(result.IsEmpty());
  // Test that we can run the code again after thread termination.
  CHECK(!isolate()->IsExecutionTerminating());
  call_count = 0;
  result = CompileRun(isolate()->GetCurrentContext(), source);
  CHECK(result.IsEmpty());
}

Persistent<String> reenter_script_1;
Persistent<String> reenter_script_2;

void DoLoopCancelTerminate(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  TryCatch try_catch(isolate);
  CHECK(!isolate->IsExecutionTerminating());
  MaybeLocal<Value> result = CompileRun(isolate->GetCurrentContext(),
                                        "var term = true;"
                                        "while(true) {"
                                        "  if (term) terminate();"
                                        "  term = false;"
                                        "}"
                                        "fail();");
  CHECK(result.IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(try_catch.Exception()->IsNull());
  CHECK(try_catch.Message().IsEmpty());
  CHECK(!try_catch.CanContinue());
  CHECK(isolate->IsExecutionTerminating());
  CHECK(try_catch.HasTerminated());
  isolate->CancelTerminateExecution();
  CHECK(!isolate->IsExecutionTerminating());
}

// Test that a single thread of JavaScript execution can terminate
// itself and then resume execution.
TEST_F(ThreadTerminationTest, TerminateCancelTerminateFromThreadItself) {
  HandleScope scope(isolate());
  Local<ObjectTemplate> global = CreateGlobalTemplate(
      isolate(), TerminateCurrentThread, DoLoopCancelTerminate);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  CHECK(!isolate()->IsExecutionTerminating());
  // Check that execution completed with correct return value.
  Local<Value> result =
      CompileRun(isolate()->GetCurrentContext(),
                 "try { doloop(); } catch(e) { fail(); } 'completed';")
          .ToLocalChecked();
  CHECK(result->Equals(isolate()->GetCurrentContext(), NewString("completed"))
            .FromJust());
}

void MicrotaskShouldNotRun(const FunctionCallbackInfo<Value>& info) {
  UNREACHABLE();
}

void MicrotaskLoopForever(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  HandleScope scope(isolate);
  // Enqueue another should-not-run task to ensure we clean out the queue
  // when we terminate.
  isolate->GetCurrentContext()->GetMicrotaskQueue()->EnqueueMicrotask(
      isolate,
      Function::New(isolate->GetCurrentContext(), MicrotaskShouldNotRun)
          .ToLocalChecked());
  CompileRun(isolate->GetCurrentContext(), "terminate(); while (true) { }");
  CHECK(isolate->IsExecutionTerminating());
}

TEST_F(ThreadTerminationTest, TerminateFromOtherThreadWhileMicrotaskRunning) {
  semaphore = new base::Semaphore(0);
  TerminatorThread thread(i_isolate());
  CHECK(thread.Start());

  isolate()->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);
  HandleScope scope(isolate());
  Local<ObjectTemplate> global =
      CreateGlobalTemplate(isolate(), Signal, DoLoop);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  auto* microtask_queue = context->GetMicrotaskQueue();
  microtask_queue->EnqueueMicrotask(
      isolate(), Function::New(context, MicrotaskLoopForever).ToLocalChecked());
  // The second task should never be run because we bail out if we're
  // terminating.
  microtask_queue->EnqueueMicrotask(
      isolate(),
      Function::New(context, MicrotaskShouldNotRun).ToLocalChecked());
  isolate()->PerformMicrotaskCheckpoint();

  isolate()->CancelTerminateExecution();
  // Should not run MicrotaskShouldNotRun.
  isolate()->PerformMicrotaskCheckpoint();

  thread.Join();
  delete semaphore;
  semaphore = nullptr;
}

static int callback_counter = 0;

static void CounterCallback(Isolate* isolate, void* data) {
  callback_counter++;
}

TEST_F(ThreadTerminationTest, PostponeTerminateException) {
  HandleScope scope(isolate());
  Local<ObjectTemplate> global =
      CreateGlobalTemplate(isolate(), TerminateCurrentThread, DoLoop);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);

  TryCatch try_catch(isolate());
  static const char* terminate_and_loop =
      "terminate(); for (var i = 0; i < 10000; i++);";

  {  // Postpone terminate execution interrupts.
    i::PostponeInterruptsScope p1(i_isolate(),
                                  i::StackGuard::TERMINATE_EXECUTION);

    // API interrupts should still be triggered.
    isolate()->RequestInterrupt(&CounterCallback, nullptr);
    CHECK_EQ(0, callback_counter);
    RunJS(terminate_and_loop);
    CHECK(!try_catch.HasTerminated());
    CHECK_EQ(1, callback_counter);

    {  // Postpone API interrupts as well.
      i::PostponeInterruptsScope p2(i_isolate(), i::StackGuard::API_INTERRUPT);

      // None of the two interrupts should trigger.
      isolate()->RequestInterrupt(&CounterCallback, nullptr);
      RunJS(terminate_and_loop);
      CHECK(!try_catch.HasTerminated());
      CHECK_EQ(1, callback_counter);
    }

    // Now the previously requested API interrupt should trigger.
    RunJS(terminate_and_loop);
    CHECK(!try_catch.HasTerminated());
    CHECK_EQ(2, callback_counter);
  }

  // Now the previously requested terminate execution interrupt should trigger.
  TryRunJS("for (var i = 0; i < 10000; i++);");
  CHECK(try_catch.HasTerminated());
  CHECK_EQ(2, callback_counter);
  isolate()->CancelTerminateExecution();
}

static void AssertFinishedCodeRun(Isolate* isolate) {
  TryCatch try_catch(isolate);
  CompileRun(isolate->GetCurrentContext(), "for (var i = 0; i < 10000; i++);");
  CHECK(!try_catch.HasTerminated());
}

void RequestTermianteAndCallAPI(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  info.GetIsolate()->TerminateExecution();
  AssertFinishedCodeRun(info.GetIsolate());
}

TEST_F(ThreadTerminationTest, ErrorObjectAfterTermination) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);
  isolate()->TerminateExecution();
  Local<Value> error = Exception::Error(NewString("error"));
  CHECK(error->IsNativeError());
}

void InnerTryCallTerminate(const FunctionCallbackInfo<Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  CHECK(!info.GetIsolate()->IsExecutionTerminating());
  Isolate* isolate = info.GetIsolate();
  Local<Object> global = isolate->GetCurrentContext()->Global();
  Local<Function> loop = Local<Function>::Cast(
      global
          ->Get(isolate->GetCurrentContext(),
                String::NewFromUtf8(isolate, "loop").ToLocalChecked())
          .ToLocalChecked());
  i::MaybeDirectHandle<i::Object> exception;
  i::MaybeDirectHandle<i::Object> result = i::Execution::TryCall(
      reinterpret_cast<i::Isolate*>(isolate), Utils::OpenDirectHandle((*loop)),
      Utils::OpenDirectHandle((*global)), {},
      i::Execution::MessageHandling::kReport, &exception);
  CHECK(result.is_null());
  CHECK(exception.is_null());
  // TryCall reschedules the termination exception.
  CHECK(info.GetIsolate()->IsExecutionTerminating());
}

TEST_F(ThreadTerminationTest, TerminationInInnerTryCall) {
  HandleScope scope(isolate());
  Local<ObjectTemplate> global_template =
      CreateGlobalTemplate(isolate(), TerminateCurrentThread, DoLoopNoCall);
  global_template->Set(NewString("inner_try_call_terminate"),
                       FunctionTemplate::New(isolate(), InnerTryCallTerminate));
  Local<Context> context = Context::New(isolate(), nullptr, global_template);
  Context::Scope context_scope(context);
  {
    TryCatch try_catch(isolate());
    TryRunJS("inner_try_call_terminate()");
    CHECK(try_catch.HasTerminated());
    // Any further exectutions in this TryCatch scope would fail.
    CHECK(isolate()->IsExecutionTerminating());
    isolate()->CancelTerminateExecution();
  }
  // Canceling termination cleared the termination exception.
  Maybe<int32_t> result =
      RunJS("2 + 2")->Int32Value(isolate()->GetCurrentContext());
  CHECK_EQ(4, result.FromJust());
  CHECK(!isolate()->IsExecutionTerminating());
}

TEST_F(ThreadTerminationTest, TerminateAndTryCall) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  Local<ObjectTemplate> global = CreateGlobalTemplate(
      isolate(), TerminateCurrentThread, DoLoopCancelTerminate);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  CHECK(!isolate()->IsExecutionTerminating());
  {
    TryCatch try_catch(isolate());
    CHECK(!isolate()->IsExecutionTerminating());
    // Terminate execution has been triggered inside TryCall, but re-requested
    // to trigger later.
    CHECK(TryRunJS("terminate(); reference_error();").IsEmpty());
    CHECK(try_catch.HasCaught());
    CHECK(!isolate()->IsExecutionTerminating());
    Local<Value> value =
        context->Global()
            ->Get(isolate()->GetCurrentContext(), NewString("terminate"))
            .ToLocalChecked();
    CHECK(value->IsFunction());
    // Any further executions in this TryCatch scope fail.
    CHECK(!isolate()->IsExecutionTerminating());
    CHECK(TryRunJS("1 + 1").IsEmpty());
    CHECK(isolate()->IsExecutionTerminating());
    isolate()->CancelTerminateExecution();
  }
  // Canceling termination cleared the termination exception.
  Maybe<int32_t> result =
      RunJS("2 + 2")->Int32Value(isolate()->GetCurrentContext());
  CHECK_EQ(4, result.FromJust());
  CHECK(!isolate()->IsExecutionTerminating());
}

class ConsoleImpl : public cppgc::GarbageCollected<ConsoleImpl>,
                    public debug::ConsoleDelegate {
 public:
  void Trace(cppgc::Visitor* visitor) const override {
    debug::ConsoleDelegate::Trace(visitor);
  }

 private:
  void Log(const debug::ConsoleCallArguments& info,
           const debug::ConsoleContext&) override {
    CompileRun(Isolate::GetCurrent()->GetCurrentContext(), "1 + 1");
  }
};

TEST_F(ThreadTerminationTest, TerminateConsole) {
  i::v8_flags.allow_natives_syntax.Set(true);
  ConsoleImpl* console_impl = cppgc::MakeGarbageCollected<ConsoleImpl>(
      isolate()->GetCppHeap()->GetAllocationHandle());
  debug::SetConsoleDelegate(isolate(), console_impl);
  HandleScope scope(isolate());
  Local<ObjectTemplate> global = CreateGlobalTemplate(
      isolate(), TerminateCurrentThread, DoLoopCancelTerminate);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  {
    // setup console global.
    HandleScope inner_scope(isolate());
    Local<String> name = String::NewFromUtf8Literal(
        isolate(), "console", NewStringType::kInternalized);
    Local<Value> console =
        context->GetExtrasBindingObject()->Get(context, name).ToLocalChecked();
    context->Global()->Set(context, name, console).FromJust();
  }

  CHECK(!isolate()->IsExecutionTerminating());
  TryCatch try_catch(isolate());
  CHECK(!isolate()->IsExecutionTerminating());
  CHECK(TryRunJS("terminate(); console.log(); fail();").IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(isolate()->IsExecutionTerminating());
  isolate()->CancelTerminateExecution();
}

TEST_F(ThreadTerminationTest, TerminationClearArrayJoinStack) {
  internal::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  Local<ObjectTemplate> global_template =
      CreateGlobalTemplate(isolate(), TerminateCurrentThread, DoLoopNoCall);
  {
    Local<Context> context = Context::New(isolate(), nullptr, global_template);
    Context::Scope context_scope(context);
    {
      TryCatch try_catch(isolate());
      TryRunJS(
          "var error = false;"
          "var a = [{toString(){if(error)loop()}}];"
          "function Join(){ return a.join();}; "
          "%PrepareFunctionForOptimization(Join);"
          "Join();"
          "%OptimizeFunctionOnNextCall(Join);"
          "error = true;"
          "Join();");
      CHECK(try_catch.HasTerminated());
      CHECK(isolate()->IsExecutionTerminating());
      isolate()->CancelTerminateExecution();
    }
    EXPECT_THAT(RunJS("a[0] = 1; Join();"), testing::IsString("1"));
  }
  {
    Local<Context> context = Context::New(isolate(), nullptr, global_template);
    Context::Scope context_scope(context);
    {
      TryCatch try_catch(isolate());
      TryRunJS(
          "var a = [{toString(){loop()}}];"
          "function Join(){ return a.join();}; "
          "Join();");
      CHECK(try_catch.HasTerminated());
      CHECK(isolate()->IsExecutionTerminating());
      isolate()->CancelTerminateExecution();
    }
    EXPECT_THAT(RunJS("a[0] = 1; Join();"), testing::IsString("1"));
  }
  {
    ConsoleImpl* console_impl = cppgc::MakeGarbageCollected<ConsoleImpl>(
        isolate()->GetCppHeap()->GetAllocationHandle());
    debug::SetConsoleDelegate(isolate(), console_impl);
    HandleScope middle_scope(isolate());
    Local<Context> context = Context::New(isolate(), nullptr, global_template);
    Context::Scope context_scope(context);
    {
      // setup console global.
      HandleScope inner_scope(isolate());
      Local<String> name = String::NewFromUtf8Literal(
          isolate(), "console", NewStringType::kInternalized);
      Local<Value> console = context->GetExtrasBindingObject()
                                 ->Get(context, name)
                                 .ToLocalChecked();
      context->Global()->Set(context, name, console).FromJust();
    }
    CHECK(!isolate()->IsExecutionTerminating());
    {
      TryCatch try_catch(isolate());
      CHECK(!isolate()->IsExecutionTerminating());
      CHECK(TryRunJS("var a = [{toString(){terminate();console.log();fail()}}];"
                     "function Join() {return a.join();}"
                     "Join();")
                .IsEmpty());
      CHECK(try_catch.HasCaught());
      CHECK(isolate()->IsExecutionTerminating());
      isolate()->CancelTerminateExecution();
    }
    EXPECT_THAT(RunJS("a[0] = 1; Join();"), testing::IsString("1"));
  }
}

class TerminatorSleeperThread : public base::Thread {
 public:
  explicit TerminatorSleeperThread(Isolate* isolate, int sleep_ms)
      : Thread(Options("TerminatorSlepperThread")),
        isolate_(isolate),
        sleep_ms_(sleep_ms) {}
  void Run() override {
    base::OS::Sleep(base::TimeDelta::FromMilliseconds(sleep_ms_));
    isolate_->TerminateExecution();
  }

 private:
  Isolate* isolate_;
  int sleep_ms_;
};

TEST_F(ThreadTerminationTest, TerminateRegExp) {
  i::v8_flags.allow_natives_syntax.Set(true);
  // We want to be stuck regexp execution, so no fallback to linear-time
  // engine.
  // TODO(mbid,v8:10765): Find a way to test interrupt support of the
  // experimental engine.
  i::v8_flags.enable_experimental_regexp_engine_on_excessive_backtracks.Set(
      false);

  HandleScope scope(isolate());
  Local<ObjectTemplate> global = CreateGlobalTemplate(
      isolate(), TerminateCurrentThread, DoLoopCancelTerminate);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  Context::Scope context_scope(context);
  CHECK(!isolate()->IsExecutionTerminating());
  TryCatch try_catch(isolate());
  CHECK(!isolate()->IsExecutionTerminating());
  CHECK(!RunJS("var re = /(x+)+y$/; re.test('x');").IsEmpty());
  CHECK(!isolate()->IsExecutionTerminating());
  TerminatorSleeperThread terminator(isolate(), 100);
  CHECK(terminator.Start());
  CHECK(TryRunJS("re.test('xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx'); fail();")
            .IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(isolate()->IsExecutionTerminating());
  isolate()->CancelTerminateExecution();
}

TEST_F(ThreadTerminationTest, TerminateInMicrotask) {
  Locker locker(isolate());
  isolate()->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);
  HandleScope scope(isolate());
  Local<ObjectTemplate> global = CreateGlobalTemplate(
      isolate(), TerminateCurrentThread, DoLoopCancelTerminate);
  Local<Context> context1 = Context::New(isolate(), nullptr, global);
  Local<Context> context2 = Context::New(isolate(), nullptr, global);
  {
    TryCatch try_catch(isolate());
    {
      Context::Scope context_scope(context1);
      CHECK(!isolate()->IsExecutionTerminating());
      CHECK(!RunJS("Promise.resolve().then(function() {"
                   "terminate(); loop(); fail();})")
                 .IsEmpty());
      CHECK(!try_catch.HasCaught());
    }
    {
      Context::Scope context_scope(context2);
      CHECK(context2 == isolate()->GetCurrentContext());
      CHECK(context2 == isolate()->GetEnteredOrMicrotaskContext());
      CHECK(!isolate()->IsExecutionTerminating());
      isolate()->PerformMicrotaskCheckpoint();
      CHECK(context2 == isolate()->GetCurrentContext());
      CHECK(context2 == isolate()->GetEnteredOrMicrotaskContext());
      CHECK(try_catch.HasCaught());
      CHECK(try_catch.HasTerminated());
      // Any further exectutions in this TryCatch scope would fail.
      CHECK(isolate()->IsExecutionTerminating());
      CHECK(!i_isolate()->stack_guard()->CheckTerminateExecution());
      isolate()->CancelTerminateExecution();
    }
  }
  CHECK(!i_isolate()->stack_guard()->CheckTerminateExecution());
  CHECK(!isolate()->IsExecutionTerminating());
}

void TerminationMicrotask(v8::Local<v8::Data> data) {
  v8::Isolate* isolate = Isolate::GetCurrent();
  // Make sure the C++ microtask executes code it the right context.
  CHECK(isolate->GetCurrentContext().IsEmpty());
  Local<Context> context = *(reinterpret_cast<Local<Context>*>(
      data.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault)));
  isolate->TerminateExecution();
  Context::Scope context_scope(context);
  CompileRun(context, "");
}

void UnreachableMicrotask(v8::Local<v8::Data> data) { UNREACHABLE(); }

TEST_F(ThreadTerminationTest, TerminateInApiMicrotask) {
  Locker locker(isolate());
  isolate()->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);
  HandleScope scope(isolate());
  Local<ObjectTemplate> global = CreateGlobalTemplate(
      isolate(), TerminateCurrentThread, DoLoopCancelTerminate);
  Local<Context> context = Context::New(isolate(), nullptr, global);
  {
    TryCatch try_catch(isolate());
    {
      Context::Scope context_scope(context);
      CHECK(!isolate()->IsExecutionTerminating());
      auto* microtask_queue = context->GetMicrotaskQueue();
      microtask_queue->EnqueueMicrotask(
          isolate(), TerminationMicrotask,
          v8::External::New(isolate(), &context,
                            v8::kExternalPointerTypeTagDefault));
      microtask_queue->EnqueueMicrotask(isolate(), UnreachableMicrotask,
                                        v8::Undefined(isolate()));
    }
    // Trigger microtask checkpoint without active context.
    isolate()->PerformMicrotaskCheckpoint();
    CHECK(try_catch.HasCaught());
    CHECK(try_catch.HasTerminated());
    CHECK(isolate()->IsExecutionTerminating());
    isolate()->CancelTerminateExecution();
  }
  CHECK(!isolate()->IsExecutionTerminating());
}

TEST_F(ThreadTerminationTest, AtomicsWaitAsyncTasksWhileTerminating) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

#ifdef V8_ENABLE_PROMISE_HOOKS
  static bool g_resolve_hook_called = false;
  auto resolve_hook = [](PromiseHookType type, Local<Promise>, Local<Value>) {
    if (type == PromiseHookType::kResolve) {
      g_resolve_hook_called = true;
    }
  };
#endif  // V8_ENABLE_PROMISE_HOOKS

  // 1. ResolveAsyncWaiterPromisesTask entered while execution is already
  // terminating must cancel the associated timeout task and leave the promise
  // pending (regression coverage for crbug.com/583152241).
  {
    Local<Promise> promise =
        RunJS(
            "const ia1 = new Int32Array(new SharedArrayBuffer(4));"
            "const p1 = Atomics.waitAsync(ia1, 0, 0, 1).value;"
            "Atomics.notify(ia1, 0);"
            "p1;")
            .As<Promise>();
    ASSERT_EQ(1, i_isolate()
                     ->native_context()
                     ->atomics_waitasync_promises()
                     ->NumberOfElements());

    {
      TryCatch try_catch(isolate());
#ifdef V8_ENABLE_PROMISE_HOOKS
      g_resolve_hook_called = false;
      START_ALLOW_USE_DEPRECATED()
      isolate()->SetPromiseHook(resolve_hook);
      END_ALLOW_USE_DEPRECATED()
#endif  // V8_ENABLE_PROMISE_HOOKS
      i_isolate()->TerminateExecution();
      ASSERT_TRUE(i_isolate()->is_execution_terminating());
      // Pump ResolveAsyncWaiterPromisesTask (and wait past the 1ms timeout so
      // any uncancelled AsyncWaiterTimeoutTask would fire).
      EmptyMessageQueues();
      EXPECT_EQ(0, i_isolate()
                       ->native_context()
                       ->atomics_waitasync_promises()
                       ->NumberOfElements());
      v8::base::OS::Sleep(v8::base::TimeDelta::FromMilliseconds(5));
      EmptyMessageQueues();
#ifdef V8_ENABLE_PROMISE_HOOKS
      START_ALLOW_USE_DEPRECATED()
      isolate()->SetPromiseHook(nullptr);
      END_ALLOW_USE_DEPRECATED()
      EXPECT_FALSE(g_resolve_hook_called);
#endif  // V8_ENABLE_PROMISE_HOOKS
      EXPECT_EQ(Promise::kPending, promise->State());
      EXPECT_TRUE(i_isolate()->is_execution_terminating());
      EXPECT_TRUE(try_catch.HasTerminated());
      isolate()->CancelTerminateExecution();
    }
    EXPECT_FALSE(i_isolate()->has_exception());
  }

  // 2. AsyncWaiterTimeoutTask (HandleAsyncWaiterTimeout) entered while
  // execution is already terminating must clean up without resolving the
  // promise or clearing termination.
  {
    Local<Promise> promise =
        RunJS(
            "const ia2 = new Int32Array(new SharedArrayBuffer(4));"
            "Atomics.waitAsync(ia2, 0, 0, 1).value;")
            .As<Promise>();
    ASSERT_EQ(1, i_isolate()
                     ->native_context()
                     ->atomics_waitasync_promises()
                     ->NumberOfElements());

    {
      TryCatch try_catch(isolate());
#ifdef V8_ENABLE_PROMISE_HOOKS
      g_resolve_hook_called = false;
      START_ALLOW_USE_DEPRECATED()
      isolate()->SetPromiseHook(resolve_hook);
      END_ALLOW_USE_DEPRECATED()
#endif  // V8_ENABLE_PROMISE_HOOKS
      i_isolate()->TerminateExecution();
      ASSERT_TRUE(i_isolate()->is_execution_terminating());
      // Pump until the 1ms AsyncWaiterTimeoutTask expires and cleans up the
      // waiter promise (looping in case an unrelated foreground task runs
      // first).
      while (i_isolate()
                 ->native_context()
                 ->atomics_waitasync_promises()
                 ->NumberOfElements() > 0) {
        ASSERT_TRUE(v8::platform::PumpMessageLoop(
            i::V8::GetCurrentPlatform(), isolate(),
            platform::MessageLoopBehavior::kWaitForWork));
      }
#ifdef V8_ENABLE_PROMISE_HOOKS
      START_ALLOW_USE_DEPRECATED()
      isolate()->SetPromiseHook(nullptr);
      END_ALLOW_USE_DEPRECATED()
      EXPECT_FALSE(g_resolve_hook_called);
#endif  // V8_ENABLE_PROMISE_HOOKS
      EXPECT_EQ(Promise::kPending, promise->State());
      EXPECT_TRUE(i_isolate()->is_execution_terminating());
      EXPECT_TRUE(try_catch.HasTerminated());
      isolate()->CancelTerminateExecution();
    }
    EXPECT_FALSE(i_isolate()->has_exception());
  }
}

// Results and counters used by the code generation callbacks below.
bool codegen_callback_allows = false;
bool host_ensure_callback_result = false;
bool host_get_code_returns_string = false;
int host_ensure_callback_calls = 0;

void PerformTerminateWithJS(Local<Context> context) {
  Isolate::GetCurrent()->TerminateExecution();
  CHECK(CompileRun(context, "1").IsEmpty());
}

void PerformTerminateWithJSWithTryCatch(Local<Context> context) {
  Isolate* isolate = Isolate::GetCurrent();
  TryCatch try_catch(isolate);
  isolate->TerminateExecution();
  CHECK(CompileRun(context, "1").IsEmpty());
  CHECK(try_catch.HasTerminated());
}

void PerformTerminateWithoutJS() {
  Isolate::GetCurrent()->TerminateExecution();
}

void PerformThrow() {
  Isolate* isolate = Isolate::GetCurrent();
  isolate->ThrowException(String::NewFromUtf8Literal(isolate, "boom"));
}

void PerformThrowAndTerminate() {
  Isolate* isolate = Isolate::GetCurrent();
  isolate->ThrowException(String::NewFromUtf8Literal(isolate, "boom"));
  isolate->TerminateExecution();
}

ModifyCodeGenerationFromStringsResult TerminateWithJSInCodeGenCallback(
    Local<Context> context, Local<Value> source, bool is_code_like) {
  PerformTerminateWithJS(context);
  return {codegen_callback_allows, {}};
}

ModifyCodeGenerationFromStringsResult
TerminateWithJSInCodeGenCallbackWithTryCatch(Local<Context> context,
                                             Local<Value> source,
                                             bool is_code_like) {
  PerformTerminateWithJSWithTryCatch(context);
  return {codegen_callback_allows, {}};
}

ModifyCodeGenerationFromStringsResult TerminateWithoutJSInCodeGenCallback(
    Local<Context> context, Local<Value> source, bool is_code_like) {
  PerformTerminateWithoutJS();
  return {codegen_callback_allows, {}};
}

ModifyCodeGenerationFromStringsResult ThrowInCodeGenCallback(
    Local<Context> context, Local<Value> source, bool is_code_like) {
  PerformThrow();
  return {codegen_callback_allows, {}};
}

ModifyCodeGenerationFromStringsResult ThrowAndTerminateInCodeGenCallback(
    Local<Context> context, Local<Value> source, bool is_code_like) {
  PerformThrowAndTerminate();
  return {codegen_callback_allows, {}};
}

MaybeLocal<String> ExtractCodeLikeFromInternalField(Local<Context> context,
                                                    Local<Object> argument) {
  if (argument->InternalFieldCount() == 1) {
    Local<Data> field = argument->GetInternalField(0);
    if (field->IsValue()) {
      Local<Value> val = field.As<Value>();
      if (val->IsString()) {
        return val.As<String>();
      }
    }
  }
  return MaybeLocal<String>();
}

bool CountingHostEnsureCallback(
    Local<Context> callee_context,
    std::span<const Local<String>> parameter_strings, Local<String> body_string,
    Local<String> code_string, CodeCompilationType compilation_type,
    std::span<const Local<Value>> parameter_args, Local<Value> body_arg) {
  host_ensure_callback_calls++;
  return host_ensure_callback_result;
}

bool TerminateWithJSInHostEnsureCallback(
    Local<Context> callee_context,
    std::span<const Local<String>> parameter_strings, Local<String> body_string,
    Local<String> code_string, CodeCompilationType compilation_type,
    std::span<const Local<Value>> parameter_args, Local<Value> body_arg) {
  PerformTerminateWithJS(callee_context);
  return host_ensure_callback_result;
}

bool TerminateWithJSInHostEnsureCallbackWithTryCatch(
    Local<Context> callee_context,
    std::span<const Local<String>> parameter_strings, Local<String> body_string,
    Local<String> code_string, CodeCompilationType compilation_type,
    std::span<const Local<Value>> parameter_args, Local<Value> body_arg) {
  PerformTerminateWithJSWithTryCatch(callee_context);
  return host_ensure_callback_result;
}

bool TerminateWithoutJSInHostEnsureCallback(
    Local<Context> callee_context,
    std::span<const Local<String>> parameter_strings, Local<String> body_string,
    Local<String> code_string, CodeCompilationType compilation_type,
    std::span<const Local<Value>> parameter_args, Local<Value> body_arg) {
  PerformTerminateWithoutJS();
  return host_ensure_callback_result;
}

bool ThrowInHostEnsureCallback(Local<Context> callee_context,
                               std::span<const Local<String>> parameter_strings,
                               Local<String> body_string,
                               Local<String> code_string,
                               CodeCompilationType compilation_type,
                               std::span<const Local<Value>> parameter_args,
                               Local<Value> body_arg) {
  PerformThrow();
  return host_ensure_callback_result;
}

bool ThrowAndTerminateInHostEnsureCallback(
    Local<Context> callee_context,
    std::span<const Local<String>> parameter_strings, Local<String> body_string,
    Local<String> code_string, CodeCompilationType compilation_type,
    std::span<const Local<Value>> parameter_args, Local<Value> body_arg) {
  PerformThrowAndTerminate();
  return host_ensure_callback_result;
}

MaybeLocal<String> MaybeHostGetCodeResult() {
  if (host_get_code_returns_string) {
    return String::NewFromUtf8Literal(Isolate::GetCurrent(),
                                      "globalThis.ran = true");
  }
  return MaybeLocal<String>();
}

MaybeLocal<String> TerminateWithJSInHostGetCodeCallback(
    Local<Context> context, Local<Object> argument) {
  PerformTerminateWithJS(context);
  return MaybeHostGetCodeResult();
}

MaybeLocal<String> TerminateWithJSInHostGetCodeCallbackWithTryCatch(
    Local<Context> context, Local<Object> argument) {
  PerformTerminateWithJSWithTryCatch(context);
  return MaybeHostGetCodeResult();
}

MaybeLocal<String> TerminateWithoutJSInHostGetCodeCallback(
    Local<Context> context, Local<Object> argument) {
  PerformTerminateWithoutJS();
  return MaybeHostGetCodeResult();
}

MaybeLocal<String> ThrowInHostGetCodeCallback(Local<Context> context,
                                              Local<Object> argument) {
  PerformThrow();
  return MaybeHostGetCodeResult();
}

MaybeLocal<String> ThrowAndTerminateInHostGetCodeCallback(
    Local<Context> context, Local<Object> argument) {
  PerformThrowAndTerminate();
  return MaybeHostGetCodeResult();
}

// Each source sets globalThis.ran only if the callback lets execution go on.
const char* const kCodeGenSources[] = {
    "eval('globalThis.ran = true')",
    "(0, eval)('globalThis.ran = true')",
    "new Function('globalThis.ran = true')()",
    "new Function({toString() { return 'globalThis.ran = true'; }})()",
    "eval(42); globalThis.ran = true",
};

const char* const kHostEnsureSources[] = {
    "eval('globalThis.ran = true')",
    "(0, eval)('globalThis.ran = true')",
    "new Function('globalThis.ran = true')()",
    "new Function({toString() { return 'globalThis.ran = true'; }})()",
    "eval(globalThis.codeLike)",
    "(0, eval)(globalThis.codeLike)",
    "new Function(globalThis.codeLike)()",
};

const char* const kHostGetCodeSources[] = {
    "eval({})",
    "(0, eval)({})",
    "new Function({})()",
    "new Function({toString() { globalThis.ran = true; return '1'; }})()",
};

class CodeGenTerminationTestBase : public ThreadTerminationTest {
 protected:
  void SetUp() override {
    // Without this flag, Debug builds replace a builtin's result with the
    // termination exception, which hides a termination that V8 ignored.
    i::v8_flags.strict_termination_checks.Set(true);
  }

  template <typename SetupFn>
  void RunTerminationCasesInMicrotask(std::span<const char* const> sources,
                                      SetupFn&& setup_context) {
    isolate()->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);
    for (const char* source : sources) {
      SCOPED_TRACE(source);
      HandleScope scope(isolate());
      Local<Context> context = Context::New(isolate());
      Context::Scope context_scope(context);
      setup_context(context);
      std::string script =
          std::string("Promise.resolve().then(() => { try { ") + source +
          " } catch { globalThis.caught = true; } })";
      RunJS(script.c_str());
      isolate()->PerformMicrotaskCheckpoint();
      CHECK(isolate()->IsExecutionTerminating());
      isolate()->CancelTerminateExecution();
      CHECK(RunJS("globalThis.ran")->IsUndefined());
      CHECK(RunJS("globalThis.caught")->IsUndefined());
    }
  }

  template <typename SetupFn>
  void RunThrowAndTerminateCases(std::span<const char* const> sources,
                                 SetupFn&& setup_context) {
    for (const char* source : sources) {
      SCOPED_TRACE(source);
      HandleScope scope(isolate());
      Local<Context> context = Context::New(isolate());
      Context::Scope context_scope(context);
      setup_context(context);
      // The termination request must survive the exception the callback
      // throws alongside it, and interrupt the for-loop.
      std::string script =
          std::string("try { ") + source + " } catch {} for (;;) {}";
      TryCatch try_catch(isolate());
      CHECK(TryRunJS(script.c_str()).IsEmpty());
      CHECK(try_catch.HasTerminated());
      isolate()->CancelTerminateExecution();
      CHECK(RunJS("globalThis.ran")->IsUndefined());
    }
  }

  template <typename SetupFn>
  void RunThrowCases(std::span<const char* const> sources,
                     SetupFn&& setup_context) {
    for (const char* source : sources) {
      SCOPED_TRACE(source);
      HandleScope scope(isolate());
      Local<Context> context = Context::New(isolate());
      Context::Scope context_scope(context);
      setup_context(context);
      std::string script = std::string("try { ") + source +
                           " } catch (e) { globalThis.caught = e; }";
      RunJS(script.c_str());
      CHECK(RunJS("globalThis.ran")->IsUndefined());
      CHECK(RunJS("globalThis.caught === 'boom'")->IsTrue());
    }
  }
};

// Regression test for https://github.com/nodejs/node/issues/67682.
START_ALLOW_USE_DEPRECATED()
class CodeGenCallbackTest : public CodeGenTerminationTestBase {
 protected:
  // Runs each source in a microtask with no TryCatch around the checkpoint,
  // and checks that the termination from the callback stops it.
  void TestTerminationInMicrotask(
      ModifyCodeGenerationFromStringsCallback2 callback) {
    isolate()->SetModifyCodeGenerationFromStringsCallback(callback);
    for (bool allows : {false, true}) {
      codegen_callback_allows = allows;
      // V8 calls the callback only for contexts that disallow code generation.
      RunTerminationCasesInMicrotask(kCodeGenSources, [](Local<Context> ctx) {
        ctx->AllowCodeGenerationFromStrings(false);
      });
    }
  }
};

TEST_F(CodeGenCallbackTest, TerminateWithJS) {
  TestTerminationInMicrotask(TerminateWithJSInCodeGenCallback);
}

TEST_F(CodeGenCallbackTest, TerminateWithJSWithTryCatch) {
  TestTerminationInMicrotask(TerminateWithJSInCodeGenCallbackWithTryCatch);
}

TEST_F(CodeGenCallbackTest, TerminateWithoutJS) {
  TestTerminationInMicrotask(TerminateWithoutJSInCodeGenCallback);
}

TEST_F(CodeGenCallbackTest, ThrowAndTerminate) {
  isolate()->SetModifyCodeGenerationFromStringsCallback(
      ThrowAndTerminateInCodeGenCallback);
  for (bool allows : {false, true}) {
    codegen_callback_allows = allows;
    RunThrowAndTerminateCases(kCodeGenSources, [](Local<Context> ctx) {
      ctx->AllowCodeGenerationFromStrings(false);
    });
  }
}

TEST_F(CodeGenCallbackTest, Throw) {
  isolate()->SetModifyCodeGenerationFromStringsCallback(ThrowInCodeGenCallback);
  for (bool allows : {false, true}) {
    codegen_callback_allows = allows;
    RunThrowCases(kCodeGenSources, [](Local<Context> ctx) {
      ctx->AllowCodeGenerationFromStrings(false);
    });
  }
}
END_ALLOW_USE_DEPRECATED()

class HostCompileStringsCallbackTest : public CodeGenTerminationTestBase {
 protected:
  static void SetupCodeLikeContext(Local<Context> context,
                                   bool allow_codegen_from_strings) {
    context->AllowCodeGenerationFromStrings(allow_codegen_from_strings);
    Isolate* isolate = Isolate::GetCurrent();
    Local<ObjectTemplate> templ = ObjectTemplate::New(isolate);
    templ->SetInternalFieldCount(1);
    templ->SetCodeLike();
    Local<Object> code_like = templ->NewInstance(context).ToLocalChecked();
    code_like->SetInternalField(
        0, String::NewFromUtf8Literal(isolate, "globalThis.ran = true"));
    CHECK(context->Global()
              ->Set(context, String::NewFromUtf8Literal(isolate, "codeLike"),
                    code_like)
              .FromJust());
  }

  void TestEnsureTerminationInMicrotask(
      HostEnsureCanCompileStringsCallback callback) {
    isolate()->SetHostCompileStringsCallbacks(callback,
                                              ExtractCodeLikeFromInternalField);
    for (bool result : {false, true}) {
      host_ensure_callback_result = result;
      RunTerminationCasesInMicrotask(
          kHostEnsureSources,
          [](Local<Context> ctx) { SetupCodeLikeContext(ctx, false); });
    }
  }

  void TestGetCodeTerminationInMicrotask(HostGetCodeForEvalCallback callback) {
    isolate()->SetHostCompileStringsCallbacks(CountingHostEnsureCallback,
                                              callback);
    for (bool allow_codegen : {false, true}) {
      for (bool returns_code : {false, true}) {
        host_get_code_returns_string = returns_code;
        host_ensure_callback_calls = 0;
        RunTerminationCasesInMicrotask(
            kHostGetCodeSources, [allow_codegen](Local<Context> ctx) {
              ctx->AllowCodeGenerationFromStrings(allow_codegen);
            });
        CHECK_EQ(0, host_ensure_callback_calls);
      }
    }
  }
};

TEST_F(HostCompileStringsCallbackTest, TerminateWithJS) {
  TestEnsureTerminationInMicrotask(TerminateWithJSInHostEnsureCallback);
}

TEST_F(HostCompileStringsCallbackTest, TerminateWithJSWithTryCatch) {
  TestEnsureTerminationInMicrotask(
      TerminateWithJSInHostEnsureCallbackWithTryCatch);
}

TEST_F(HostCompileStringsCallbackTest, TerminateWithoutJS) {
  TestEnsureTerminationInMicrotask(TerminateWithoutJSInHostEnsureCallback);
}

TEST_F(HostCompileStringsCallbackTest, ThrowAndTerminate) {
  isolate()->SetHostCompileStringsCallbacks(
      ThrowAndTerminateInHostEnsureCallback, ExtractCodeLikeFromInternalField);
  for (bool result : {false, true}) {
    host_ensure_callback_result = result;
    RunThrowAndTerminateCases(kHostEnsureSources, [](Local<Context> ctx) {
      SetupCodeLikeContext(ctx, false);
    });
  }
}

TEST_F(HostCompileStringsCallbackTest, Throw) {
  isolate()->SetHostCompileStringsCallbacks(ThrowInHostEnsureCallback,
                                            ExtractCodeLikeFromInternalField);
  for (bool result : {false, true}) {
    host_ensure_callback_result = result;
    RunThrowCases(kHostEnsureSources,
                  [](Local<Context> ctx) { SetupCodeLikeContext(ctx, false); });
  }
}

TEST_F(HostCompileStringsCallbackTest, GetCodeForEvalTerminateWithJS) {
  TestGetCodeTerminationInMicrotask(TerminateWithJSInHostGetCodeCallback);
}

TEST_F(HostCompileStringsCallbackTest,
       GetCodeForEvalTerminateWithJSWithTryCatch) {
  TestGetCodeTerminationInMicrotask(
      TerminateWithJSInHostGetCodeCallbackWithTryCatch);
}

TEST_F(HostCompileStringsCallbackTest, GetCodeForEvalTerminateWithoutJS) {
  TestGetCodeTerminationInMicrotask(TerminateWithoutJSInHostGetCodeCallback);
}

TEST_F(HostCompileStringsCallbackTest, GetCodeForEvalThrowAndTerminate) {
  isolate()->SetHostCompileStringsCallbacks(
      CountingHostEnsureCallback, ThrowAndTerminateInHostGetCodeCallback);
  for (bool allow_codegen : {false, true}) {
    for (bool returns_code : {false, true}) {
      host_get_code_returns_string = returns_code;
      host_ensure_callback_calls = 0;
      RunThrowAndTerminateCases(
          kHostGetCodeSources, [allow_codegen](Local<Context> ctx) {
            ctx->AllowCodeGenerationFromStrings(allow_codegen);
          });
      CHECK_EQ(0, host_ensure_callback_calls);
    }
  }
}

TEST_F(HostCompileStringsCallbackTest, GetCodeForEvalThrow) {
  isolate()->SetHostCompileStringsCallbacks(CountingHostEnsureCallback,
                                            ThrowInHostGetCodeCallback);
  for (bool allow_codegen : {false, true}) {
    for (bool returns_code : {false, true}) {
      host_get_code_returns_string = returns_code;
      host_ensure_callback_calls = 0;
      RunThrowCases(kHostGetCodeSources, [allow_codegen](Local<Context> ctx) {
        ctx->AllowCodeGenerationFromStrings(allow_codegen);
      });
      CHECK_EQ(0, host_ensure_callback_calls);
    }
  }
}

TEST_F(ThreadTerminationTest, NestedTryCatchResetAtCallDepthZero) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

  TryCatch outer(isolate());
  {
    TryCatch inner(isolate());
    isolate()->TerminateExecution();
    EXPECT_TRUE(TryRunJS("1 + 1").IsEmpty());
    EXPECT_TRUE(inner.HasTerminated());
    // Reset() on a nested TryCatch at call depth zero must not swallow
    // termination for the outer TryCatch.
    inner.Reset();
    EXPECT_TRUE(inner.HasTerminated());
    EXPECT_TRUE(isolate()->IsExecutionTerminating());
  }
  EXPECT_TRUE(outer.HasTerminated());
  EXPECT_TRUE(isolate()->IsExecutionTerminating());
  isolate()->CancelTerminateExecution();
}

}  // namespace v8
