// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/microtask-queue.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

#include "include/cppgc/persistent.h"
#include "include/v8-data.h"
#include "include/v8-external.h"
#include "include/v8-function.h"
#include "src/debug/debug-interface.h"
#include "src/heap/factory.h"
#include "src/objects/foreign.h"
#include "src/objects/js-array-inl.h"
#include "src/objects/js-objects-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/promise-inl.h"
#include "src/objects/visitors.h"
#include "test/common/flag-utils.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

using Closure = std::function<void()>;

template <typename T>
T* GetRaw(const cppgc::Persistent<T>& ptr) {
  return ptr.Get();
}

void RunStdFunction(void* data) {
  std::unique_ptr<Closure> f(static_cast<Closure*>(data));
  (*f)();
}

void RunStdFunctionWithData(v8::Local<v8::Data> data) {
  v8::Local<v8::External> ext = data.As<v8::External>();
  std::unique_ptr<Closure> f(
      static_cast<Closure*>(ext->Value(v8::kExternalPointerTypeTagDefault)));
  (*f)();
}

template <typename TMixin>
class WithFinalizationRegistryMixin : public TMixin {
 public:
  WithFinalizationRegistryMixin() = default;
  ~WithFinalizationRegistryMixin() override = default;
  WithFinalizationRegistryMixin(const WithFinalizationRegistryMixin&) = delete;
  WithFinalizationRegistryMixin& operator=(
      const WithFinalizationRegistryMixin&) = delete;

  static void SetUpTestSuite() {
    CHECK_NULL(save_flags_);
    save_flags_ = new SaveFlags();
    v8_flags.expose_gc.Set(true);
    v8_flags.allow_natives_syntax.Set(true);
    TMixin::SetUpTestSuite();
  }

  static void TearDownTestSuite() {
    TMixin::TearDownTestSuite();
    CHECK_NOT_NULL(save_flags_);
    delete save_flags_;
    save_flags_ = nullptr;
  }

 private:
  static SaveFlags* save_flags_;
};

template <typename TMixin>
SaveFlags* WithFinalizationRegistryMixin<TMixin>::save_flags_ = nullptr;

using TestWithNativeContextAndFinalizationRegistry =  //
    WithInternalIsolateMixin<                         //
        WithContextMixin<                             //
            WithFinalizationRegistryMixin<            //
                WithIsolateScopeMixin<                //
                    WithIsolateMixin<                 //
                        WithDefaultPlatformMixin<     //
                            ::testing::Test>>>>>>;

namespace {

class DummyAsyncEventDelegate : public debug::AsyncEventDelegate {
 public:
  void AsyncEventOccurred(debug::DebugAsyncActionType type, int id,
                          bool is_blackboxed, int skip_frame_count) override {}
};

}  // namespace

struct MicrotaskQueueTestConfig {
  bool runtime_promise_hook;
  bool callback_v8_data;
};

class MicrotaskQueueTest
    : public TestWithNativeContextAndFinalizationRegistry,
      public ::testing::WithParamInterface<MicrotaskQueueTestConfig> {
 public:
  template <typename F>
  DirectHandle<Microtask> NewMicrotask(F&& f) {
    auto* closure = new Closure(std::forward<F>(f));
    DirectHandle<Foreign> runner = factory()->NewForeign<kMicrotaskCallbackTag>(
        GetParam().callback_v8_data
            ? reinterpret_cast<Address>(&RunStdFunctionWithData)
            : reinterpret_cast<Address>(&RunStdFunction));

    DirectHandle<Object> data;
    if (GetParam().callback_v8_data) {
      v8::Local<v8::External> ext_data = v8::External::New(
          v8_isolate(), closure, v8::kExternalPointerTypeTagDefault);
      data = Utils::OpenDirectHandle(*ext_data);
    } else {
      data = factory()->NewForeign<kMicrotaskCallbackDataTag>(
          reinterpret_cast<Address>(closure));
    }
    return factory()->NewCallbackTask(runner, data);
  }

  template <typename F>
  void Enqueue(F&& f) {
    auto* closure = new Closure(std::forward<F>(f));
    if (GetParam().callback_v8_data) {
      v8::Local<v8::External> data = v8::External::New(
          v8_isolate(), closure, v8::kExternalPointerTypeTagDefault);
      microtask_queue()->EnqueueMicrotask(v8_isolate(), &RunStdFunctionWithData,
                                          data);
    } else {
      microtask_queue()->EnqueueMicrotask(v8_isolate(), &RunStdFunction,
                                          closure);
    }
  }

  void SetUp() override {
    microtask_queue_ = MicrotaskQueue::New(isolate());
    native_context()->set_microtask_queue(isolate(), microtask_queue());

    if (GetParam().runtime_promise_hook) {
      // Use an AsyncEventDelegate to switch the implementation to
      // ResolvePromise runtime, instead of ResolvePromise builtin.
      isolate()->set_async_event_delegate(&async_event_delegate_);
    }
  }

  void TearDown() override {
    if (microtask_queue()) {
      microtask_queue()->RunMicrotasks(isolate());
      context()->DetachGlobal();
    }
    if (GetParam().runtime_promise_hook) {
      isolate()->set_async_event_delegate(nullptr);
    }
  }

  MicrotaskQueue* microtask_queue() const { return GetRaw(microtask_queue_); }

  void ClearTestMicrotaskQueue() {
    context()->DetachGlobal();
    microtask_queue_ = nullptr;
  }

  template <size_t N>
  DirectHandle<Name> NameFromChars(const char (&chars)[N]) {
    return isolate()->factory()->NewStringFromStaticChars(chars);
  }

 private:
  DummyAsyncEventDelegate async_event_delegate_;
  cppgc::Persistent<MicrotaskQueue> microtask_queue_;
};

class RecordingVisitor : public RootVisitor {
 public:
  RecordingVisitor() = default;
  ~RecordingVisitor() override = default;

  void VisitRootPointers(Root root, const char* description,
                         FullObjectSlot start, FullObjectSlot end) override {
    for (FullObjectSlot current = start; current != end; ++current) {
      visited_.push_back(*current);
    }
  }

  const std::vector<Tagged<Object>>& visited() const { return visited_; }

 private:
  std::vector<Tagged<Object>> visited_;
};

// Sanity check. Ensure a microtask is stored in a queue and run.
TEST_P(MicrotaskQueueTest, EnqueueAndRun) {
  bool ran = false;
  EXPECT_EQ(0, microtask_queue()->capacity());
  EXPECT_EQ(0, microtask_queue()->size());
  Enqueue([this, &ran] {
    EXPECT_FALSE(ran);
    ran = true;
    EXPECT_TRUE(microtask_queue()->HasMicrotasksSuppressions());
  });
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity, microtask_queue()->capacity());
  EXPECT_EQ(1, microtask_queue()->size());
  EXPECT_EQ(1, microtask_queue()->RunMicrotasks(isolate()));
  EXPECT_TRUE(ran);
  EXPECT_EQ(0, microtask_queue()->size());
}

// The public v8::MicrotaskQueue policy accessors control auto-running for
// this queue, independently of Isolate::SetMicrotasksPolicy().
TEST_P(MicrotaskQueueTest, SetMicrotasksPolicy) {
  v8::MicrotaskQueue* api_queue = microtask_queue();
  api_queue->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);
  EXPECT_EQ(MicrotasksPolicy::kExplicit, api_queue->GetMicrotasksPolicy());
  EXPECT_EQ(MicrotasksPolicy::kExplicit,
            microtask_queue()->microtasks_policy());

  bool ran = false;
  Enqueue([&ran] { ran = true; });
  // With kExplicit, completing a script run does not drain this queue.
  RunJS("0");
  EXPECT_FALSE(ran);
  EXPECT_EQ(1, microtask_queue()->size());

  // With kAuto it does.
  api_queue->SetMicrotasksPolicy(MicrotasksPolicy::kAuto);
  EXPECT_EQ(MicrotasksPolicy::kAuto, api_queue->GetMicrotasksPolicy());
  RunJS("0");
  EXPECT_TRUE(ran);
  EXPECT_EQ(0, microtask_queue()->size());
}

// Check for a buffer growth.
TEST_P(MicrotaskQueueTest, BufferGrowth) {
  int count = 0;

  // Enqueue and flush the queue first to have non-zero |start_|.
  Enqueue([&count] { EXPECT_EQ(0, count++); });
  EXPECT_EQ(1, microtask_queue()->RunMicrotasks(isolate()));

  EXPECT_LT(0, microtask_queue()->capacity());
  EXPECT_EQ(0, microtask_queue()->size());
  EXPECT_EQ(1, microtask_queue()->start());

  // Fill the queue with Microtasks.
  for (int i = 1; i <= MicrotaskQueue::kMinimumCapacity; ++i) {
    Enqueue([&count, i] { EXPECT_EQ(i, count++); });
  }
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity, microtask_queue()->capacity());
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity, microtask_queue()->size());

  // Add another to grow the ring buffer.
  Enqueue([&] { EXPECT_EQ(MicrotaskQueue::kMinimumCapacity + 1, count++); });

  EXPECT_LT(MicrotaskQueue::kMinimumCapacity, microtask_queue()->capacity());
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity + 1, microtask_queue()->size());

  // Run all pending Microtasks to ensure they run in the proper order.
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity + 1,
            microtask_queue()->RunMicrotasks(isolate()));
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity + 2, count);
}

// Pending Microtasks in MicrotaskQueues are strong roots. Ensure they are
// visited exactly once.
TEST_P(MicrotaskQueueTest, VisitRoot) {
  // Ensure that the ring buffer has separate in-use region.
  for (int i = 0; i < MicrotaskQueue::kMinimumCapacity / 2 + 1; ++i) {
    Enqueue([] {});
  }
  EXPECT_EQ(MicrotaskQueue::kMinimumCapacity / 2 + 1,
            microtask_queue()->RunMicrotasks(isolate()));

  std::vector<Tagged<Object>> expected;
  for (int i = 0; i < MicrotaskQueue::kMinimumCapacity / 2 + 1; ++i) {
    DirectHandle<Microtask> microtask = NewMicrotask([] {});
    expected.push_back(*microtask);
    microtask_queue()->EnqueueMicrotask(*microtask);
  }
  EXPECT_GT(microtask_queue()->start() + microtask_queue()->size(),
            microtask_queue()->capacity());

  RecordingVisitor visitor;
  microtask_queue()->IterateMicrotasks(&visitor);

  std::vector<Tagged<Object>> actual = visitor.visited();
  std::sort(expected.begin(), expected.end());
  std::sort(actual.begin(), actual.end());
  EXPECT_EQ(expected, actual);
}

TEST_P(MicrotaskQueueTest, PromiseHandlerContext) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  Local<v8::Context> v8_context2 = v8::Context::New(v8_isolate());
  Local<v8::Context> v8_context3 = v8::Context::New(v8_isolate());
  Local<v8::Context> v8_context4 = v8::Context::New(v8_isolate());
  DirectHandle<Context> context2 =
      Utils::OpenDirectHandle(*v8_context2, isolate());
  DirectHandle<Context> context3 =
      Utils::OpenDirectHandle(*v8_context3, isolate());
  DirectHandle<Context> context4 =
      Utils::OpenDirectHandle(*v8_context3, isolate());
  context2->native_context()->set_microtask_queue(isolate(), microtask_queue());
  context3->native_context()->set_microtask_queue(isolate(), microtask_queue());
  context4->native_context()->set_microtask_queue(isolate(), microtask_queue());

  DirectHandle<JSFunction> handler;
  DirectHandle<JSProxy> proxy;
  DirectHandle<JSProxy> revoked_proxy;
  DirectHandle<JSBoundFunction> bound;

  // Create a JSFunction on |context2|
  {
    v8::Context::Scope scope(v8_context2);
    handler = RunJS<JSFunction>("()=>{}");
    EXPECT_EQ(*context2,
              *JSReceiver::GetContextForMicrotask(handler).ToHandleChecked());
  }

  // Create a JSProxy on |context3|.
  {
    v8::Context::Scope scope(v8_context3);
    ASSERT_TRUE(
        v8_context3->Global()
            ->Set(v8_context3, NewString("handler"), Utils::ToLocal(handler))
            .FromJust());
    proxy = RunJS<JSProxy>("new Proxy(handler, {})");
    revoked_proxy = RunJS<JSProxy>(
        "let {proxy, revoke} = Proxy.revocable(handler, {});"
        "revoke();"
        "proxy");
    EXPECT_EQ(*context2,
              *JSReceiver::GetContextForMicrotask(proxy).ToHandleChecked());
    EXPECT_TRUE(JSReceiver::GetContextForMicrotask(revoked_proxy).is_null());
  }

  // Create a JSBoundFunction on |context4|.
  // Note that its CreationContext and ContextForTaskCancellation is |context2|.
  {
    v8::Context::Scope scope(v8_context4);
    ASSERT_TRUE(
        v8_context4->Global()
            ->Set(v8_context4, NewString("handler"), Utils::ToLocal(handler))
            .FromJust());
    bound = RunJS<JSBoundFunction>("handler.bind()");
    EXPECT_EQ(*context2,
              *JSReceiver::GetContextForMicrotask(bound).ToHandleChecked());
  }

  // Give the objects to the main context.
  SetGlobalProperty("handler", Utils::ToLocal(handler));
  SetGlobalProperty("proxy", Utils::ToLocal(proxy));
  SetGlobalProperty("revoked_proxy", Utils::ToLocal(revoked_proxy));
  SetGlobalProperty("bound", Utils::ToLocal(Cast<JSReceiver>(bound)));
  RunJS(
      "Promise.resolve().then(handler);"
      "Promise.reject().catch(proxy);"
      "Promise.resolve().then(revoked_proxy);"
      "Promise.resolve().then(bound);");

  ASSERT_EQ(4, microtask_queue()->size());
  DirectHandle<Microtask> microtask1(microtask_queue()->get(0), isolate());
  ASSERT_TRUE(IsPromiseFulfillReactionJobTask(*microtask1));
  EXPECT_EQ(*context2,
            Cast<PromiseFulfillReactionJobTask>(microtask1)->context());

  DirectHandle<Microtask> microtask2(microtask_queue()->get(1), isolate());
  ASSERT_TRUE(IsPromiseRejectReactionJobTask(*microtask2));
  EXPECT_EQ(*context2,
            Cast<PromiseRejectReactionJobTask>(microtask2)->context());

  DirectHandle<Microtask> microtask3(microtask_queue()->get(2), isolate());
  ASSERT_TRUE(IsPromiseFulfillReactionJobTask(*microtask3));
  // |microtask3| corresponds to a PromiseReaction for |revoked_proxy|.
  // As |revoked_proxy| doesn't have a context, the current context should be
  // used as the fallback context.
  EXPECT_EQ(*native_context(),
            Cast<PromiseFulfillReactionJobTask>(microtask3)->context());

  DirectHandle<Microtask> microtask4(microtask_queue()->get(3), isolate());
  ASSERT_TRUE(IsPromiseFulfillReactionJobTask(*microtask4));
  EXPECT_EQ(*context2,
            Cast<PromiseFulfillReactionJobTask>(microtask4)->context());

  v8_context4->DetachGlobal();
  v8_context3->DetachGlobal();
  v8_context2->DetachGlobal();
}

TEST_P(MicrotaskQueueTest, DetachGlobal_Enqueue) {
  EXPECT_EQ(0, microtask_queue()->size());

  // Detach MicrotaskQueue from the current context.
  context()->DetachGlobal();

  // No microtask should be enqueued after DetachGlobal call.
  EXPECT_EQ(0, microtask_queue()->size());
  RunJS("Promise.resolve().then(()=>{})");
  EXPECT_EQ(0, microtask_queue()->size());
}

TEST_P(MicrotaskQueueTest, DetachGlobal_Run) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  EXPECT_EQ(0, microtask_queue()->size());

  // Enqueue microtasks to the current context.
  DirectHandle<JSArray> ran = RunJS<JSArray>(
      "var ran = [false, false, false, false];"
      "Promise.resolve().then(() => { ran[0] = true; });"
      "Promise.reject().catch(() => { ran[1] = true; });"
      "ran");

  DirectHandle<JSFunction> function =
      RunJS<JSFunction>("(function() { ran[2] = true; })");
  DirectHandle<CallableTask> callable =
      factory()->NewCallableTask(function, Utils::OpenDirectHandle(*context()));
  microtask_queue()->EnqueueMicrotask(*callable);

  // The handler should not run at this point.
  const int kNumExpectedTasks = 3;
  for (int i = 0; i < kNumExpectedTasks; ++i) {
    EXPECT_TRUE(
        IsFalse(*Object::GetElement(isolate(), ran, i).ToHandleChecked()));
  }
  EXPECT_EQ(kNumExpectedTasks, microtask_queue()->size());

  // Detach MicrotaskQueue from the current context.
  context()->DetachGlobal();

  // RunMicrotasks processes pending Microtasks, but Microtasks that are
  // associated to a detached context should be cancelled and should not take
  // effect.
  microtask_queue()->RunMicrotasks(isolate());
  EXPECT_EQ(0, microtask_queue()->size());
  for (int i = 0; i < kNumExpectedTasks; ++i) {
    EXPECT_TRUE(
        IsFalse(*Object::GetElement(isolate(), ran, i).ToHandleChecked()));
  }
}

TEST_P(MicrotaskQueueTest, DetachGlobal_PromiseResolveThenableJobTask) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  RunJS(
      "var resolve;"
      "var promise = new Promise(r => { resolve = r; });"
      "promise.then(() => {});"
      "resolve({});");

  // A PromiseResolveThenableJobTask is pending in the MicrotaskQueue.
  EXPECT_EQ(1, microtask_queue()->size());

  // Detach MicrotaskQueue from the current context.
  context()->DetachGlobal();

  // RunMicrotasks processes the pending Microtask, but Microtasks that are
  // associated to a detached context should be cancelled and should not take
  // effect.
  // As PromiseResolveThenableJobTask queues another task for resolution,
  // the return value is 2 if it ran.
  EXPECT_EQ(1, microtask_queue()->RunMicrotasks(isolate()));
  EXPECT_EQ(0, microtask_queue()->size());
}

TEST_P(MicrotaskQueueTest, DetachGlobal_ResolveThenableForeignThen) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  DirectHandle<JSArray> result = RunJS<JSArray>(
      "let result = [false];"
      "result");
  DirectHandle<JSFunction> then =
      RunJS<JSFunction>("() => { result[0] = true; }");

  DirectHandle<JSPromise> stale_promise;

  {
    // Create a context with its own microtask queue.
    cppgc::Persistent<MicrotaskQueue> sub_microtask_queue =
        MicrotaskQueue::New(isolate());

    sub_microtask_queue->set_microtasks_policy(MicrotasksPolicy::kExplicit);
    Local<v8::Context> sub_context = v8::Context::New(
        v8_isolate(),
        /* extensions= */ nullptr,
        /* global_template= */ MaybeLocal<ObjectTemplate>(),
        /* global_object= */ MaybeLocal<Value>(),
        /* internal_fields_deserializer= */ DeserializeInternalFieldsCallback(),
        GetRaw(sub_microtask_queue));

    {
      v8::Context::Scope scope(sub_context);
      CHECK(sub_context->Global()
                ->Set(sub_context, NewString("then"),
                      Utils::ToLocal(Cast<JSReceiver>(then)))
                .FromJust());

      ASSERT_EQ(0, microtask_queue()->size());
      ASSERT_EQ(0, sub_microtask_queue->size());
      ASSERT_TRUE(
          IsFalse(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));

      // With a regular thenable, a microtask is queued on the sub-context.
      RunJS<JSPromise>("Promise.resolve({ then: cb => cb(1) })");
      EXPECT_EQ(0, microtask_queue()->size());
      EXPECT_EQ(1, sub_microtask_queue->size());
      EXPECT_TRUE(
          IsFalse(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));

      // But when the `then` method comes from another context, a microtask is
      // instead queued on the main context.
      stale_promise = RunJS<JSPromise>("Promise.resolve({ then })");
      EXPECT_EQ(1, microtask_queue()->size());
      EXPECT_EQ(1, sub_microtask_queue->size());
      EXPECT_TRUE(
          IsFalse(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));
    }

    sub_context->DetachGlobal();
  }

  EXPECT_EQ(1, microtask_queue()->size());
  EXPECT_TRUE(
      IsFalse(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));

  EXPECT_EQ(1, microtask_queue()->RunMicrotasks(isolate()));
  EXPECT_EQ(0, microtask_queue()->size());
  EXPECT_TRUE(
      IsTrue(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));
}

TEST_P(MicrotaskQueueTest, DetachGlobal_ResolveThenableNativeThen) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);

  // A native promise object built in the main context.
  DirectHandle<JSPromise> resolution =
      RunJS<JSPromise>("Promise.resolve(true)");

  {
    // Create a context with its own microtask queue.
    cppgc::Persistent<MicrotaskQueue> sub_microtask_queue =
        MicrotaskQueue::New(isolate());
    sub_microtask_queue->set_microtasks_policy(MicrotasksPolicy::kExplicit);
    Local<v8::Context> sub_context = v8::Context::New(
        v8_isolate(),
        /* extensions= */ nullptr,
        /* global_template= */ MaybeLocal<ObjectTemplate>(),
        /* global_object= */ MaybeLocal<Value>(),
        /* internal_fields_deserializer= */ DeserializeInternalFieldsCallback(),
        GetRaw(sub_microtask_queue));

    {
      v8::Context::Scope scope(sub_context);
      CHECK(sub_context->Global()
                ->Set(sub_context, NewString("resolution"),
                      Utils::ToLocal(Cast<JSReceiver>(resolution)))
                .FromJust());

      // A native promise object built in the sub-context.
      DirectHandle<JSPromise> sub_resolution =
          RunJS<JSPromise>("Promise.resolve(true)");

      CHECK(sub_context->Global()
                ->Set(sub_context, NewString("sub_resolution"),
                      Utils::ToLocal(Cast<JSReceiver>(sub_resolution)))
                .FromJust());

      ASSERT_EQ(0, microtask_queue()->size());
      ASSERT_EQ(0, sub_microtask_queue->size());

      // With a resolution from the sub-context, a microtask is enqueued on the
      // sub-context.
      RunJS<JSPromise>("(async () => { await sub_resolution; })()");
      EXPECT_EQ(0, microtask_queue()->size());
      EXPECT_EQ(1, sub_microtask_queue->size());

      // But when the resolution comes from the main context, a microtask is
      // enqueued on the main context.
      RunJS<JSPromise>("(async () => { await resolution; })()");
      EXPECT_EQ(1, microtask_queue()->size());
      EXPECT_EQ(1, sub_microtask_queue->size());
    }

    sub_context->DetachGlobal();
  }
}

TEST_P(MicrotaskQueueTest, DetachGlobal_HandlerContext) {
  // EnqueueMicrotask should use the context associated to the handler instead
  // of the current context. E.g.
  //   // At Context A.
  //   let resolved = Promise.resolve();
  //   // Call DetachGlobal on A, so that microtasks associated to A is
  //   // cancelled.
  //
  //   // At Context B.
  //   let handler = () => {
  //     console.log("here");
  //   };
  //   // The microtask to run |handler| should be associated to B instead of A,
  //   // so that handler runs even |resolved| is on the detached context A.
  //   resolved.then(handler);

  DirectHandle<JSReceiver> results =
      isolate()->factory()->NewJSObjectWithNullProto();

  // These belong to a stale Context.
  DirectHandle<JSPromise> stale_resolved_promise;
  DirectHandle<JSPromise> stale_rejected_promise;
  DirectHandle<JSReceiver> stale_handler;

  Local<v8::Context> sub_context = v8::Context::New(v8_isolate());
  {
    v8::Context::Scope scope(sub_context);
    stale_resolved_promise = RunJS<JSPromise>("Promise.resolve()");
    stale_rejected_promise = RunJS<JSPromise>("Promise.reject()");
    stale_handler = RunJS<JSReceiver>(
        "(results, label) => {"
        "  results[label] = true;"
        "}");
  }
  // DetachGlobal() cancels all microtasks associated to the context.
  sub_context->DetachGlobal();
  sub_context.Clear();

  SetGlobalProperty("results", Utils::ToLocal(results));
  SetGlobalProperty("stale_resolved_promise",
                    Utils::ToLocal(Cast<JSReceiver>(stale_resolved_promise)));
  SetGlobalProperty("stale_rejected_promise",
                    Utils::ToLocal(Cast<JSReceiver>(stale_rejected_promise)));
  SetGlobalProperty("stale_handler", Utils::ToLocal(stale_handler));

  // Set valid handlers to stale promises.
  RunJS(
      "stale_resolved_promise.then(() => {"
      "  results['stale_resolved_promise'] = true;"
      "})");
  RunJS(
      "stale_rejected_promise.catch(() => {"
      "  results['stale_rejected_promise'] = true;"
      "})");
  microtask_queue()->RunMicrotasks(isolate());
  EXPECT_TRUE(JSReceiver::HasProperty(isolate(), results,
                                      NameFromChars("stale_resolved_promise"))
                  .FromJust());
  EXPECT_TRUE(JSReceiver::HasProperty(isolate(), results,
                                      NameFromChars("stale_rejected_promise"))
                  .FromJust());

  // Set stale handlers to valid promises.
  RunJS(
      "Promise.resolve("
      "    stale_handler.bind(null, results, 'stale_handler_resolve'))");
  RunJS(
      "Promise.reject("
      "    stale_handler.bind(null, results, 'stale_handler_reject'))");
  microtask_queue()->RunMicrotasks(isolate());
  EXPECT_FALSE(JSReceiver::HasProperty(isolate(), results,
                                       NameFromChars("stale_handler_resolve"))
                   .FromJust());
  EXPECT_FALSE(JSReceiver::HasProperty(isolate(), results,
                                       NameFromChars("stale_handler_reject"))
                   .FromJust());
}

TEST_P(MicrotaskQueueTest, DetachGlobal_Chain) {
  DirectHandle<JSPromise> stale_rejected_promise;

  Local<v8::Context> sub_context = v8::Context::New(v8_isolate());
  {
    v8::Context::Scope scope(sub_context);
    stale_rejected_promise = RunJS<JSPromise>("Promise.reject()");
  }
  sub_context->DetachGlobal();
  sub_context.Clear();

  SetGlobalProperty("stale_rejected_promise",
                    Utils::ToLocal(Cast<JSReceiver>(stale_rejected_promise)));
  DirectHandle<JSArray> result = RunJS<JSArray>(
      "let result = [false];"
      "stale_rejected_promise"
      "  .then(() => {})"
      "  .catch(() => {"
      "    result[0] = true;"
      "  });"
      "result");
  microtask_queue()->RunMicrotasks(isolate());
  EXPECT_TRUE(
      IsTrue(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));
}

TEST_P(MicrotaskQueueTest, DetachGlobal_InactiveHandler) {
  Local<v8::Context> sub_context = v8::Context::New(v8_isolate());
  Utils::OpenDirectHandle(*sub_context)
      ->native_context()
      ->set_microtask_queue(isolate(), microtask_queue());

  DirectHandle<JSArray> result;
  DirectHandle<JSFunction> stale_handler;
  DirectHandle<JSPromise> stale_promise;
  {
    v8::Context::Scope scope(sub_context);
    result = RunJS<JSArray>("var result = [false, false]; result");
    stale_handler = RunJS<JSFunction>("() => { result[0] = true; }");
    stale_promise = RunJS<JSPromise>(
        "var stale_promise = new Promise(()=>{});"
        "stale_promise");
    RunJS("stale_promise.then(() => { result [1] = true; });");
  }
  sub_context->DetachGlobal();
  sub_context.Clear();

  // The context of |stale_handler| and |stale_promise| is detached at this
  // point.
  // Ensure that resolution handling for |stale_handler| is cancelled without
  // crash. Also, the resolution of |stale_promise| is also cancelled.

  SetGlobalProperty("stale_handler", Utils::ToLocal(stale_handler));
  RunJS("%EnqueueMicrotask(stale_handler)");

  JSPromise::Fulfill(
      stale_promise,
      direct_handle(ReadOnlyRoots(isolate()).undefined_value(), isolate()));

  microtask_queue()->RunMicrotasks(isolate());
  EXPECT_TRUE(
      IsFalse(*Object::GetElement(isolate(), result, 0).ToHandleChecked()));
  EXPECT_TRUE(
      IsFalse(*Object::GetElement(isolate(), result, 1).ToHandleChecked()));
}

TEST_P(MicrotaskQueueTest, MicrotasksScope) {
  ASSERT_NE(isolate()->default_microtask_queue(), microtask_queue());
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kScoped);

  bool ran = false;
  {
    MicrotasksScope scope(v8_isolate(), microtask_queue(),
                          MicrotasksScope::kRunMicrotasks);
    Enqueue([&ran]() {
      EXPECT_FALSE(ran);
      ran = true;
    });
  }
  EXPECT_TRUE(ran);
}

TEST_P(MicrotaskQueueTest,
       CacheInvalidatedOnGCAndPopulatedByPrepareForContext) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);

  // Enqueue via Promise to populate the IsolateData microtask queue cache.
  RunJS("var ran = 0; Promise.resolve().then(() => { ran++; });");
  EXPECT_EQ(*native_context(), isolate()->current_microtask_native_context());
  EXPECT_EQ(microtask_queue(),
            isolate()->isolate_data()->current_microtask_queue());

  // Minor GC must unconditionally clear the cache.
  InvokeMinorGC(isolate());
  EXPECT_EQ(Smi::zero(), isolate()->current_microtask_native_context());
  EXPECT_EQ(nullptr, isolate()->isolate_data()->current_microtask_queue());

  // Enqueue a second microtask to repopulate, then run Major GC.
  RunJS("Promise.resolve().then(() => { ran++; });");
  EXPECT_EQ(*native_context(), isolate()->current_microtask_native_context());
  EXPECT_EQ(microtask_queue(),
            isolate()->isolate_data()->current_microtask_queue());

  InvokeAtomicMajorGC(isolate());
  EXPECT_EQ(Smi::zero(), isolate()->current_microtask_native_context());
  EXPECT_EQ(nullptr, isolate()->isolate_data()->current_microtask_queue());

  // RunMicrotasks::PrepareForContext must repopulate the cache on miss and
  // reuse it for the second microtask.
  EXPECT_EQ(2, microtask_queue()->RunMicrotasks(isolate()));
  EXPECT_EQ(2, Smi::ToInt(*RunJS<Smi>("ran")));
  EXPECT_EQ(*native_context(), isolate()->current_microtask_native_context());
  EXPECT_EQ(microtask_queue(),
            isolate()->isolate_data()->current_microtask_queue());
}

TEST_P(MicrotaskQueueTest, CacheInvalidatedOnDetachMidRunMicrotasks) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);

  Local<v8::Context> sub_context = v8::Context::New(v8_isolate());
  Utils::OpenDirectHandle(*sub_context)
      ->native_context()
      ->set_microtask_queue(isolate(), microtask_queue());

  DirectHandle<JSArray> ran;
  {
    v8::Context::Scope scope(sub_context);
    ran = RunJS<JSArray>("var ran = [false, false]; ran");
    RunJS("Promise.resolve().then(() => { ran[0] = true; });");
    // Enqueue a C++ callback in between that detaches sub_context while
    // last_entered_context == sub_nc and the cache holds (sub_nc, mq).
    Enqueue([&sub_context]() { sub_context->DetachGlobal(); });
    RunJS("Promise.resolve().then(() => { ran[1] = true; });");
  }

  // RunMicrotasks executes: microtask 0 (populates cache + sets
  // last_entered_context = sub_nc), callback (detaches sub_context and clears
  // cache), microtask 1 (must bail out in PrepareForContext!).
  microtask_queue()->RunMicrotasks(isolate());
  EXPECT_TRUE(IsTrue(*Object::GetElement(isolate(), ran, 0).ToHandleChecked()));
  EXPECT_TRUE(
      IsFalse(*Object::GetElement(isolate(), ran, 1).ToHandleChecked()));
  EXPECT_EQ(Smi::zero(), isolate()->current_microtask_native_context());
  EXPECT_EQ(nullptr, isolate()->isolate_data()->current_microtask_queue());
}

TEST_P(MicrotaskQueueTest, CacheInvalidatedOnSetMicrotaskQueue) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  MicrotaskQueue* other_mq = MicrotaskQueue::New(isolate());
  cppgc::Persistent<MicrotaskQueue> keep_alive(other_mq);

  // Populate cache with native_context().
  RunJS("Promise.resolve().then(() => {});");
  EXPECT_EQ(*native_context(), isolate()->current_microtask_native_context());
  EXPECT_EQ(microtask_queue(),
            isolate()->isolate_data()->current_microtask_queue());
  microtask_queue()->RunMicrotasks(isolate());

  // SetMicrotaskQueue requires no entered context.
  context()->Exit();
  context()->SetMicrotaskQueue(other_mq);
  EXPECT_EQ(Smi::zero(), isolate()->current_microtask_native_context());
  EXPECT_EQ(nullptr, isolate()->isolate_data()->current_microtask_queue());

  // Restore original queue and re-enter for TearDown.
  context()->SetMicrotaskQueue(microtask_queue());
  context()->Enter();
}

TEST_P(MicrotaskQueueTest, SetMicrotaskQueueMovesContextMicrotasks) {
  MicrotaskQueue* mq1 = MicrotaskQueue::New(isolate());
  MicrotaskQueue* mq2 = MicrotaskQueue::New(isolate());
  MicrotaskQueue* mq3 = MicrotaskQueue::New(isolate());
  mq1->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  mq2->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  mq3->set_microtasks_policy(MicrotasksPolicy::kExplicit);
  cppgc::Persistent<MicrotaskQueue> keep_mq1(mq1);
  cppgc::Persistent<MicrotaskQueue> keep_mq2(mq2);
  cppgc::Persistent<MicrotaskQueue> keep_mq3(mq3);

  std::vector<std::string> log;
  auto install_record = [&](Local<v8::Context> ctx) {
    v8::Context::Scope scope(ctx);
    Local<v8::FunctionTemplate> record_tpl = v8::FunctionTemplate::New(
        v8_isolate(),
        [](const v8::FunctionCallbackInfo<v8::Value>& info) {
          auto* out = static_cast<std::vector<std::string>*>(
              info.Data().As<v8::External>()->Value(
                  v8::kExternalPointerTypeTagDefault));
          v8::String::Utf8Value s(info.GetIsolate(), info[0]);
          out->emplace_back(*s);
        },
        v8::External::New(v8_isolate(), &log,
                          v8::kExternalPointerTypeTagDefault));
    ctx->Global()
        ->Set(ctx, NewString("record"),
              record_tpl->GetFunction(ctx).ToLocalChecked())
        .Check();
  };
  auto eval_in = [&](Local<v8::Context> ctx, const char* src) {
    v8::Context::Scope scope(ctx);
    v8::Local<v8::String> code =
        v8::String::NewFromUtf8(v8_isolate(), src).ToLocalChecked();
    v8::Script::Compile(ctx, code).ToLocalChecked()->Run(ctx).ToLocalChecked();
  };

  // Exit the test fixture's context so SetMicrotaskQueue sees 0 entered
  // contexts.
  context()->Exit();

  Local<v8::Context> ctx_a = v8::Context::New(
      v8_isolate(), nullptr, MaybeLocal<ObjectTemplate>(), MaybeLocal<Value>(),
      DeserializeInternalFieldsCallback(), mq1);
  Local<v8::Context> ctx_b = v8::Context::New(
      v8_isolate(), nullptr, MaybeLocal<ObjectTemplate>(), MaybeLocal<Value>(),
      DeserializeInternalFieldsCallback(), mq1);
  install_record(ctx_a);
  install_record(ctx_b);

  // Advance mq1's ring-buffer start_ so subsequent enqueues wrap around
  // capacity_ (kMinimumCapacity == 8).
  for (int i = 0; i < 6; ++i) {
    mq1->EnqueueMicrotask(*NewMicrotask([]() {}));
  }
  EXPECT_EQ(6, mq1->RunMicrotasks(isolate()));
  EXPECT_GT(mq1->start(), 0);

  // Enqueue a mix of tasks on mq1 exceeding the remaining tail of capacity_ so
  // the ring buffer wraps around: ctx_a (PromiseReaction, AsyncResume,
  // PromiseResolveThenable, CallableTask), ctx_b (PromiseReaction), and raw
  // CallbackTasks.
  eval_in(ctx_b, "Promise.resolve().then(() => record('b1'));");
  eval_in(ctx_a, "Promise.resolve().then(() => record('a:reaction'));");
  mq1->EnqueueMicrotask(*NewMicrotask([&]() { log.emplace_back("cb1"); }));
  eval_in(ctx_a, "(async () => { await 0; record('a:async'); })();");
  eval_in(ctx_a,
          "Promise.resolve({ then(r) { record('a:thenable'); r(); } });");
  eval_in(ctx_b, "Promise.resolve().then(() => record('b2'));");
  {
    v8::Context::Scope scope(ctx_a);
    v8::Local<v8::String> code = v8::String::NewFromUtf8Literal(
        v8_isolate(), "() => record('a:callable')");
    v8::Local<v8::Value> fn = v8::Script::Compile(ctx_a, code)
                                  .ToLocalChecked()
                                  ->Run(ctx_a)
                                  .ToLocalChecked();
    mq1->EnqueueMicrotask(v8_isolate(), fn.As<v8::Function>());
  }
  mq1->EnqueueMicrotask(*NewMicrotask([&]() { log.emplace_back("cb2"); }));

  // Move ctx_a across two hops (mq1 -> mq2 -> mq3) before draining. Only
  // ctx_a's Promise/async tasks move; CallableTask and CallbackTask stay in
  // mq1.
  ctx_a->SetMicrotaskQueue(mq2);
  EXPECT_EQ(5, mq1->size());
  EXPECT_EQ(3, mq2->size());
  ctx_a->SetMicrotaskQueue(mq3);
  EXPECT_EQ(0, mq2->size());
  EXPECT_EQ(3, mq3->size());
  // Setting the same queue is a no-op.
  ctx_a->SetMicrotaskQueue(mq3);
  EXPECT_EQ(3, mq3->size());

  // Draining mq1 runs ctx_b, CallableTasks, and CallbackTasks in FIFO order.
  EXPECT_EQ(5, mq1->RunMicrotasks(isolate()));
  EXPECT_EQ(std::vector<std::string>({"b1", "cb1", "b2", "a:callable", "cb2"}),
            log);

  // Draining mq2 runs nothing.
  EXPECT_EQ(0, mq2->RunMicrotasks(isolate()));

  // Draining mq3 runs all three migrated ctx_a Promise/async tasks in FIFO
  // order.
  log.clear();
  EXPECT_EQ(3, mq3->RunMicrotasks(isolate()));
  EXPECT_EQ(std::vector<std::string>({"a:reaction", "a:async", "a:thenable"}),
            log);

  // Re-enter the fixture context for TearDown.
  context()->Enter();
}

#ifdef V8_COMPRESS_POINTERS
TEST_P(MicrotaskQueueTest, CacheSafeUnderHandleAliasingAndGC) {
  microtask_queue()->set_microtasks_policy(MicrotasksPolicy::kExplicit);

  // Regression test for crbug.com/508092629: simulate in-sandbox corruption
  // aliasing a custom realm's CppHeapPointerHandle into main's NativeContext.
  // The corruption intentionally breaks invariants checked by --verify-heap.
#ifdef VERIFY_HEAP
  FlagScope<bool> no_verify_heap(&v8_flags.verify_heap, false);
#endif
  DirectHandle<NativeContext> main_nc = native_context();
  CppHeapPointerSlot main_slot =
      main_nc->RawCppHeapPointerField(NativeContext::kMicrotaskQueueOffset);
  CppHeapPointerHandle main_handle = main_slot.Relaxed_LoadHandle();

  // Populate cache with aliased custom handle, restore main's handle,
  // drop and sweep the custom MicrotaskQueue while main_nc stays alive, then
  // enqueue >kMinimumCapacity microtasks in main_nc to force buffer growth.
  {
    cppgc::WeakPersistent<MicrotaskQueue> weak_custom_mq;
    {
      v8::HandleScope scope(v8_isolate());
      MicrotaskQueue* custom_mq = MicrotaskQueue::New(isolate());
      custom_mq->set_microtasks_policy(MicrotasksPolicy::kExplicit);
      weak_custom_mq = custom_mq;
      Local<v8::Context> sub_context = v8::Context::New(
          v8_isolate(), nullptr, MaybeLocal<ObjectTemplate>(),
          MaybeLocal<Value>(), DeserializeInternalFieldsCallback(), custom_mq);
      Tagged<NativeContext> sub_nc =
          Utils::OpenDirectHandle(*sub_context)->native_context();
      CppHeapPointerHandle custom_handle =
          sub_nc->RawCppHeapPointerField(NativeContext::kMicrotaskQueueOffset)
              .Relaxed_LoadHandle();

      // Alias custom handle into main_nc and populate the IsolateData cache.
      main_slot.Release_StoreHandle(custom_handle);
      RunJS("Promise.resolve().then(() => {});");
      EXPECT_EQ(*main_nc, isolate()->current_microtask_native_context());
      EXPECT_EQ(custom_mq,
                isolate()->isolate_data()->current_microtask_queue());

      // Restore main_nc's handle so main_nc no longer traces custom_mq, and
      // clear custom_mq's pending microtasks. sub_context is not detached
      // since that would invalidate the cache independently of the GC.
      main_slot.Release_StoreHandle(main_handle);
      custom_mq->ClearMicrotasks();
      EXPECT_EQ(*main_nc, isolate()->current_microtask_native_context());
      EXPECT_EQ(custom_mq,
                isolate()->isolate_data()->current_microtask_queue());
    }

    // Force complete unified-heap GC & sweeping without conservative stack
    // scanning; custom_mq must be reclaimed while main_nc remains alive.
    {
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(
          isolate()->heap());
      InvokeAtomicMajorGC(isolate());
      InvokeAtomicMajorGC(isolate());
    }
    EXPECT_EQ(nullptr, weak_custom_mq.Get());
    EXPECT_EQ(Smi::zero(), isolate()->current_microtask_native_context());
    EXPECT_EQ(nullptr, isolate()->isolate_data()->current_microtask_queue());

    // Enqueue 20 microtasks (> kMinimumCapacity = 8) in main_nc; must use
    // main's live queue without dereferencing freed custom_mq.
    RunJS(
        "var count = 0;"
        "for (let i = 0; i < 20; i++) {"
        "  Promise.resolve().then(() => { count++; });"
        "}");
    EXPECT_EQ(20, microtask_queue()->RunMicrotasks(isolate()));
    EXPECT_EQ(20, Smi::ToInt(*RunJS<Smi>("count")));
  }
}
#endif  // V8_COMPRESS_POINTERS

INSTANTIATE_TEST_SUITE_P(
    , MicrotaskQueueTest,
    ::testing::Values(MicrotaskQueueTestConfig{false, false},
                      MicrotaskQueueTestConfig{false, true},
                      MicrotaskQueueTestConfig{true, false},
                      MicrotaskQueueTestConfig{true, true}),
    [](const ::testing::TestParamInfo<MicrotaskQueueTest::ParamType>& info) {
      std::string name =
          info.param.runtime_promise_hook ? "runtime" : "builtin";
      name += "_";
      name += info.param.callback_v8_data ? "v8data" : "rawptr";
      return name;
    });

}  // namespace internal
}  // namespace v8
