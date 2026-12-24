#ifdef V8_USE_PERFETTO

#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "node_mutex.h"
#include "node_test_fixture.h"
#include "tracing/agent_perfetto.h"

using node::ConditionVariable;
using node::Mutex;
using node::tracing::AgentWriterHandle;
using node::tracing::PerfettoTracingAgent;
using node::tracing::TraceWriter;

namespace {

constexpr char kMarkerEventName[] = "PerfettoReaderTeardownMarker";

// Trace data written before each disconnect. It must exceed what Perfetto reads
// per task (kApproxBytesPerTask in TracingServiceImpl::ReadBuffersIntoConsumer,
// 32 KiB) so the final read spans several tasks and the stop can be delivered
// between them.
constexpr size_t kFillerBytes = 128 * 1024;
constexpr size_t kFillerPayloadSize = 64;

// Shared with the test so it can inspect what the writer saw after the reader
// that owned the writer is gone.
struct WriterLog {
  Mutex mutex;
  ConditionVariable destroyed_cv;
  std::string data;
  bool flushed = false;
  bool appended_after_flush = false;
  bool destroyed = false;
};

class RecordingWriter : public TraceWriter {
 public:
  explicit RecordingWriter(std::shared_ptr<WriterLog> log)
      : log_(std::move(log)) {}

  ~RecordingWriter() override {
    Mutex::ScopedLock lock(log_->mutex);
    log_->destroyed = true;
    log_->destroyed_cv.Broadcast(lock);
  }

  void AppendTraceChunk(std::vector<char> chunk) override {
    Mutex::ScopedLock lock(log_->mutex);
    if (log_->flushed) log_->appended_after_flush = true;
    log_->data.append(chunk.begin(), chunk.end());
  }

  void Flush(bool blocking) override {
    Mutex::ScopedLock lock(log_->mutex);
    if (blocking) log_->flushed = true;
  }

 private:
  std::shared_ptr<WriterLog> log_;
};

}  // namespace

class PerfettoTracingAgentTest : public NodeZeroIsolateTestFixture {};

// Disconnecting a client must deliver the trace data from the final read to
// the writer, and flush it, before the reader is torn down. Perfetto delivers
// that read and the session stop as separate tasks, so the loop is there to
// give either order a chance to occur.
TEST_F(PerfettoTracingAgentTest, DisconnectDrainsFinalReadBeforeTeardown) {
  auto* agent =
      static_cast<PerfettoTracingAgent*>(node::tracing::Agent::GetInstance());
  ASSERT_NE(agent, nullptr);

  // The agent's tracing thread exits once it has no clients left, and the
  // agent does not restart it, so keep one client for the whole test. It
  // subscribes to a category nothing writes to, so the filler goes into one
  // session only. Perfetto drops track events when its shared memory buffer
  // is full.
  AgentWriterHandle keep_alive = agent->AddClient(
      {"__keep_alive"},
      std::make_unique<RecordingWriter>(std::make_shared<WriterLog>()),
      PerfettoTracingAgent::kIgnoreDefaultCategories);

  for (int i = 0; i < 50; i++) {
    auto log = std::make_shared<WriterLog>();
    AgentWriterHandle handle =
        agent->AddClient({"node"},
                         std::make_unique<RecordingWriter>(log),
                         PerfettoTracingAgent::kIgnoreDefaultCategories);

    for (size_t j = 0; j < kFillerBytes / kFillerPayloadSize; j++) {
      TRACE_EVENT_INSTANT(
          "node", "Filler", "payload", std::string(kFillerPayloadSize, 'x'));
    }
    TRACE_EVENT_INSTANT("node", perfetto::StaticString(kMarkerEventName));

    handle.reset();

    Mutex::ScopedLock lock(log->mutex);
    while (!log->destroyed) log->destroyed_cv.Wait(lock);

    EXPECT_TRUE(log->flushed) << "iteration " << i;
    EXPECT_FALSE(log->appended_after_flush) << "iteration " << i;
    EXPECT_NE(log->data.find(kMarkerEventName), std::string::npos)
        << "iteration " << i;
  }
}

#endif  // V8_USE_PERFETTO
