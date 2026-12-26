#include "node_internals.h"
#include "libplatform/libplatform.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include "gtest/gtest.h"
#include "node_test_fixture.h"

// This task increments the given run counter and reposts itself until the
// repost counter reaches zero.
class RepostingTask : public v8::Task {
 public:
  explicit RepostingTask(int repost_count,
                         int* run_count,
                         v8::Isolate* isolate,
                         node::NodePlatform* platform)
      : repost_count_(repost_count),
        run_count_(run_count),
        isolate_(isolate),
        platform_(platform) {}

  // v8::Task implementation
  void Run() final {
    ++*run_count_;
    if (repost_count_ > 0) {
      --repost_count_;
      std::shared_ptr<v8::TaskRunner> task_runner =
          platform_->GetForegroundTaskRunner(isolate_,
                                             v8::TaskPriority::kUserBlocking);
      task_runner->PostTask(std::make_unique<RepostingTask>(
          repost_count_, run_count_, isolate_, platform_));
    }
  }

 private:
  int repost_count_;
  int* run_count_;
  v8::Isolate* isolate_;
  node::NodePlatform* platform_;
};

class PlatformTest : public EnvironmentTestFixture {};

TEST_F(PlatformTest, SkipNewTasksInFlushForegroundTasks) {
  v8::Isolate::Scope isolate_scope(isolate_);
  const v8::HandleScope handle_scope(isolate_);
  const Argv argv;
  Env env {handle_scope, argv};
  int run_count = 0;
  std::shared_ptr<v8::TaskRunner> task_runner =
      platform->GetForegroundTaskRunner(isolate_,
                                        v8::TaskPriority::kUserBlocking);
  task_runner->PostTask(
      std::make_unique<RepostingTask>(2, &run_count, isolate_, platform.get()));
  EXPECT_TRUE(platform->FlushForegroundTasks(isolate_));
  EXPECT_EQ(1, run_count);
  EXPECT_TRUE(platform->FlushForegroundTasks(isolate_));
  EXPECT_EQ(2, run_count);
  EXPECT_TRUE(platform->FlushForegroundTasks(isolate_));
  EXPECT_EQ(3, run_count);
  EXPECT_FALSE(platform->FlushForegroundTasks(isolate_));
}

// Tests the registration of an abstract `IsolatePlatformDelegate` instance as
// opposed to the more common `uv_loop_s*` version of `RegisterIsolate`.
TEST_F(NodeZeroIsolateTestFixture, IsolatePlatformDelegateTest) {
  // Allocate isolate
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = allocator.get();
  create_params.cpp_heap =
      v8::CppHeap::Create(platform.get(), v8::CppHeapCreateParams{{}})
          .release();
  auto isolate = v8::Isolate::Allocate();
  CHECK_NOT_NULL(isolate);

  // Register *first*, then initialize
  auto delegate = std::make_shared<node::PerIsolatePlatformData>(
    isolate,
    &current_loop);
  platform->RegisterIsolate(isolate, delegate.get());
  v8::Isolate::Initialize(isolate, create_params);

  // Try creating Context + IsolateData + Environment
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);

    auto context = node::NewContext(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);

    std::unique_ptr<node::IsolateData, decltype(&node::FreeIsolateData)>
      isolate_data{node::CreateIsolateData(isolate,
                                           &current_loop,
                                           platform.get()),
                   node::FreeIsolateData};
    CHECK(isolate_data);

    std::unique_ptr<node::Environment, decltype(&node::FreeEnvironment)>
      environment{node::CreateEnvironment(isolate_data.get(),
                                          context,
                                          {},
                                          {}),
                  node::FreeEnvironment};
    CHECK(environment);
  }

  // Graceful shutdown
  delegate->Shutdown();
  platform->DisposeIsolate(isolate);
}

TEST_F(PlatformTest, TracingControllerNullptr) {
  v8::TracingController* orig_controller = node::GetTracingController();
  node::SetTracingController(nullptr);
  EXPECT_EQ(node::GetTracingController(), nullptr);

  v8::Isolate::Scope isolate_scope(isolate_);
  const v8::HandleScope handle_scope(isolate_);
  const Argv argv;
  Env env {handle_scope, argv};

  node::LoadEnvironment(*env, [&](const node::StartExecutionCallbackInfo& info)
                                  -> v8::MaybeLocal<v8::Value> {
    return v8::Null(isolate_);
  });

  node::SetTracingController(orig_controller);
  EXPECT_EQ(node::GetTracingController(), orig_controller);
}

class RecordingTask : public v8::Task {
 public:
  RecordingTask(std::vector<int>* log, int id) : log_(log), id_(id) {}
  void Run() override { log_->push_back(id_); }

 private:
  std::vector<int>* log_;
  int id_;
};

TEST(TaskQueueTest, HigherPriorityFirstThenPostingOrder) {
  std::vector<int> log;
  {
    node::TaskQueue<v8::Task> queue;
    for (int i = 0; i < 64; i++) {
      queue.Lock().Push(std::make_unique<RecordingTask>(&log, i));
    }
    for (std::unique_ptr<v8::Task>& task : queue.Lock().PopAll()) task->Run();
    for (int i = 64; i < 96; i++) {
      queue.Lock().Push(std::make_unique<RecordingTask>(&log, i));
    }
    while (std::unique_ptr<v8::Task> task = queue.Lock().Pop()) task->Run();
  }
  ASSERT_EQ(log.size(), 96u);
  for (int i = 0; i < 96; i++) EXPECT_EQ(log[i], i);

  log.clear();
  {
    using v8::TaskPriority;
    node::TaskQueue<node::TaskQueueEntry> queue;
    const TaskPriority priorities[] = {TaskPriority::kUserVisible,
                                       TaskPriority::kBestEffort,
                                       TaskPriority::kUserBlocking,
                                       TaskPriority::kUserVisible,
                                       TaskPriority::kUserBlocking,
                                       TaskPriority::kBestEffort,
                                       TaskPriority::kUserVisible};
    int id = 0;
    for (TaskPriority priority : priorities) {
      queue.Lock().Push(std::make_unique<node::TaskQueueEntry>(
          std::make_unique<RecordingTask>(&log, id++), priority));
    }
    for (std::unique_ptr<node::TaskQueueEntry>& entry : queue.Lock().PopAll()) {
      entry->task->Run();
    }
  }
  const std::vector<int> expected = {2, 4, 0, 3, 6, 1, 5};
  EXPECT_EQ(log, expected);
}

TEST(TaskQueueTest, PriorityOrderWithInterleavedPushAndPop) {
  using v8::TaskPriority;
  std::vector<int> log;
  node::TaskQueue<node::TaskQueueEntry> queue;
  auto push = [&](int id, TaskPriority priority) {
    queue.Lock().Push(std::make_unique<node::TaskQueueEntry>(
        std::make_unique<RecordingTask>(&log, id), priority));
  };
  auto run_next = [&]() {
    std::unique_ptr<node::TaskQueueEntry> entry = queue.Lock().Pop();
    if (!entry) return false;
    entry->task->Run();
    return true;
  };

  push(0, TaskPriority::kUserVisible);
  push(1, TaskPriority::kBestEffort);
  push(2, TaskPriority::kUserBlocking);
  EXPECT_TRUE(run_next());
  push(3, TaskPriority::kUserVisible);
  push(4, TaskPriority::kUserBlocking);
  EXPECT_TRUE(run_next());
  EXPECT_TRUE(run_next());
  push(5, TaskPriority::kUserBlocking);
  while (run_next()) {
  }
  // The queue must stay usable after it becomes empty.
  push(6, TaskPriority::kBestEffort);
  EXPECT_TRUE(run_next());
  EXPECT_FALSE(run_next());

  const std::vector<int> expected = {2, 4, 0, 5, 3, 1, 6};
  EXPECT_EQ(log, expected);
}

TEST(TaskQueueTest, OutstandingCompletionAndStop) {
  using v8::TaskPriority;
  std::vector<int> log;
  node::TaskQueue<node::TaskQueueEntry> queue;
  auto push = [&](TaskPriority priority) {
    auto entry = std::make_unique<node::TaskQueueEntry>(
        std::make_unique<RecordingTask>(&log, 0), priority);
    const bool is_outstanding = entry->is_outstanding();
    queue.Lock().Push(std::move(entry), is_outstanding);
  };

  push(TaskPriority::kUserBlocking);
  push(TaskPriority::kUserVisible);
  std::unique_ptr<node::TaskQueueEntry> entry = queue.Lock().BlockingPop();
  ASSERT_TRUE(entry);
  EXPECT_TRUE(entry->is_outstanding());
  {
    auto locked = queue.Lock();
    locked.NotifyOfOutstandingCompletion();
    entry = locked.BlockingPop();
  }
  ASSERT_TRUE(entry);
  EXPECT_FALSE(entry->is_outstanding());
  // Hangs if the completion was not reported.
  queue.Lock().BlockingDrain();

  // A stopped queue returns no task even if items remain queued, while the
  // completion reported under the same lock still unblocks BlockingDrain().
  push(TaskPriority::kUserBlocking);
  push(TaskPriority::kUserVisible);
  entry = queue.Lock().BlockingPop();
  ASSERT_TRUE(entry);
  queue.Lock().Stop();
  {
    auto locked = queue.Lock();
    locked.NotifyOfOutstandingCompletion();
    EXPECT_FALSE(locked.BlockingPop());
  }
  queue.Lock().BlockingDrain();
}

class CountingTask : public v8::Task {
 public:
  explicit CountingTask(std::atomic<int>* count) : count_(count) {}
  void Run() override { (*count_)++; }

 private:
  std::atomic<int>* count_;
};

TEST_F(NodeZeroIsolateTestFixture, WorkerThreadCountExcludesDelayedScheduler) {
  v8::TracingController* orig_controller = node::GetTracingController();
  {
    node::NodePlatform local_platform(4, orig_controller);
    EXPECT_EQ(local_platform.NumberOfWorkerThreads(), 4);
  }
  {
    node::NodePlatform local_platform(1, orig_controller);
    EXPECT_EQ(local_platform.NumberOfWorkerThreads(), 1);
  }
  EXPECT_EQ(node::GetTracingController(), orig_controller);
}

// Counts the tasks that are posted to the worker threads and discards them.
class CountingPlatform : public node::NodePlatform {
 public:
  CountingPlatform(int thread_pool_size,
                   v8::TracingController* tracing_controller)
      : NodePlatform(thread_pool_size, tracing_controller) {}

  void PostTaskOnWorkerThreadImpl(v8::TaskPriority priority,
                                  std::unique_ptr<v8::Task> task,
                                  const v8::SourceLocation& location) override {
    posted_tasks_++;
  }
  int posted_tasks() const { return posted_tasks_; }

 private:
  int posted_tasks_ = 0;
};

class WideJobTask : public v8::JobTask {
 public:
  void Run(v8::JobDelegate* delegate) override {}
  size_t GetMaxConcurrency(size_t worker_count) const override { return 16; }
};

TEST_F(NodeZeroIsolateTestFixture, BestEffortJobUsesAtMostTwoWorkers) {
  auto count_workers = [](int thread_pool_size, v8::TaskPriority priority) {
    CountingPlatform local_platform(thread_pool_size,
                                    node::GetTracingController());
    std::unique_ptr<v8::JobHandle> job =
        local_platform.PostJob(priority, std::make_unique<WideJobTask>());
    job->Cancel();
    return local_platform.posted_tasks();
  };
  EXPECT_EQ(count_workers(4, v8::TaskPriority::kBestEffort), 2);
  EXPECT_EQ(count_workers(3, v8::TaskPriority::kBestEffort), 2);
  EXPECT_EQ(count_workers(1, v8::TaskPriority::kBestEffort), 1);
  EXPECT_EQ(count_workers(4, v8::TaskPriority::kUserVisible), 4);
  EXPECT_EQ(count_workers(4, v8::TaskPriority::kUserBlocking), 4);
}

TEST_F(NodeZeroIsolateTestFixture, WorkerTaskRunnerConcurrentPostAndDrain) {
  constexpr int kProducers = 4;
  constexpr int kTasksPerProducer = 512;
  node::WorkerThreadsTaskRunner runner(4, node::PlatformDebugLogLevel::kNone);
  std::atomic<int> blocking_count{0};
  std::atomic<int> visible_count{0};

  auto post = [&](v8::TaskPriority priority, std::atomic<int>* count) {
    runner.PostTask(priority,
                    std::make_unique<CountingTask>(count),
                    v8::SourceLocation::Current());
  };

  // Drain while other threads post tasks.
  std::vector<std::thread> producers;
  for (int i = 0; i < kProducers; i++) {
    producers.emplace_back([&]() {
      for (int j = 0; j < kTasksPerProducer; j++) {
        post(v8::TaskPriority::kUserVisible, &visible_count);
        post(v8::TaskPriority::kUserBlocking, &blocking_count);
        if (j % 64 == 0) runner.BlockingDrain();
      }
    });
  }
  for (std::thread& producer : producers) producer.join();
  runner.BlockingDrain();
  EXPECT_EQ(blocking_count, kProducers * kTasksPerProducer);

  // Post one task at a time, so that the workers and the draining thread
  // repeatedly go to sleep. A missed wakeup makes this loop hang.
  for (int i = 1; i <= kTasksPerProducer; i++) {
    post(v8::TaskPriority::kUserBlocking, &blocking_count);
    runner.BlockingDrain();
    EXPECT_EQ(blocking_count, kProducers * kTasksPerProducer + i);
  }

  // BlockingDrain() does not wait for user-visible tasks, and Shutdown() drops
  // the tasks that are still queued. Wait for the user-visible tasks before the
  // shutdown. A lost task makes this loop hang.
  while (visible_count < kProducers * kTasksPerProducer) {
    std::this_thread::yield();
  }
  runner.Shutdown();
  EXPECT_EQ(visible_count, kProducers * kTasksPerProducer);
}
