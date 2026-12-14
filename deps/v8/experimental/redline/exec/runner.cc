// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/exec/runner.h"

#include <unistd.h>

#include "experimental/redline/base/log.h"

namespace redline {

namespace {
constexpr const char* kLog = "runner";
// Minimum time limit for startup execution of an empty script.
constexpr uint64_t kInitTimeoutUs = 10'000'000;

// Tells `coverage` if the current process of `child` runs with optimized
// code coverage, and if a process of this target can run with it. The
// random flags come before the fixed flags.
void NoteOptimizedCoverage(const TargetOptions& options,
                           const ReprlChild& child, CoverageMap* coverage) {
  std::vector<std::string> args = child.random_args();
  args.insert(args.end(), options.args.begin(), options.args.end());
  const bool requested = CoverageMap::RequestsOptimizedCoverage(args);
  coverage->SetOptimizedCoverage(requested,
                                 requested || options.random_args != nullptr);
}
}  // namespace

// static
std::unique_ptr<ScriptRunner> ScriptRunner::Create(const TargetOptions& options,
                                                   int id, std::string* error) {
  std::unique_ptr<ScriptRunner> runner(new ScriptRunner(options, id));
  runner->coverage_ = CoverageMap::Create(id, error);
  if (!runner->coverage_) {
    return nullptr;
  }
  CoverageMap::Watch watch;
  watch.edges = options.watch_edges;
  watch.optimized = options.watch_optimized;
  runner->coverage_->SetWatch(std::move(watch));
  runner->coverage_->SetTargetKind(options.kind);
  runner->child_ = ReprlChild::Create(
      options.ToReprlOptions(runner->coverage_->shm_name()), error);
  if (!runner->child_) {
    return nullptr;
  }
  return runner;
}

ScriptRunner::ScriptRunner(TargetOptions options, int id)
    : options_(std::move(options)), id_(id) {}

ScriptRunner::~ScriptRunner() = default;

bool ScriptRunner::Initialize(std::string* error) {
  if (initialized_) {
    return true;
  }
  // An empty script lets the target start up and publish its edge count.
  Execution execution;
  const uint64_t init_timeout_us =
      std::max(options_.timeout_us, kInitTimeoutUs);
  if (!child_->Execute("", init_timeout_us, &execution, error)) {
    return false;
  }
  if (!execution.succeeded()) {
    *error = StringPrintf(
        "The target cannot even run an empty script (%s, exit code %d, "
        "signal %d). stderr: %s",
        OutcomeName(execution.outcome), execution.exit_code, execution.signal,
        execution.stderr_output.c_str());
    return false;
  }
  NoteOptimizedCoverage(options_, *child_, coverage_.get());
  if (!coverage_->FinishInitialization(error)) {
    return false;
  }
  initialized_ = true;
  REDLINE_VLOG(kLog, "Runner %d ready: %u edges instrumented, target pid %d",
               id_, coverage_->num_edges(), static_cast<int>(child_->pid()));
  return true;
}

void ScriptRunner::Account(const Execution& execution) {
  stats_.executions++;
  stats_.total_exec_time_us += execution.exec_time_us;
  switch (execution.outcome) {
    case Outcome::kSucceeded:
      stats_.succeeded++;
      break;
    case Outcome::kFailed:
      stats_.failed++;
      break;
    case Outcome::kCrashed:
      stats_.crashed++;
      break;
    case Outcome::kTimedOut:
      stats_.timed_out++;
      break;
  }
}

bool ScriptRunner::ExecuteWithRetry(std::string_view script,
                                    uint64_t timeout_us, Execution* execution,
                                    std::string* error) {
  if (script.size() > ReprlChild::kMaxDataSize) {
    // A script above the channel limit fails on every target. Keep the current
    // target alive and return at once without a retry.
    *execution = Execution();
    *error = StringPrintf("Script too large (%zu bytes)", script.size());
    stats_.infrastructure_failures++;
    return false;
  }
  const uint64_t spawns_before = child_->total_spawns();
  if (child_->Execute(script, timeout_us, execution, error)) {
    // A new process (after a crash, a timeout or a respawn) publishes its
    // edge count again. It must fit the coverage map.
    if (child_->total_spawns() != spawns_before) {
      NoteOptimizedCoverage(options_, *child_, coverage_.get());
      if (!coverage_->FinishInitialization(error)) {
        child_->Kill();
        return false;
      }
    }
    coverage_->Refresh();
    return true;
  }
  // Like Fuzzilli: retry once with a fresh instance after a short pause;
  // transient failures (e.g. a child that died between executions) are
  // expected now and then.
  stats_.infrastructure_failures++;
  REDLINE_WARN(kLog,
               "Script execution failed: %s. Retrying with a fresh target.",
               error->c_str());
  usleep(100 * 1000);
  child_->Kill();
  coverage_->ClearBitmap();
  if (child_->Execute(script, timeout_us, execution, error)) {
    // A respawned child publishes its edge count again; make sure it is
    // the same binary.
    NoteOptimizedCoverage(options_, *child_, coverage_.get());
    if (!coverage_->FinishInitialization(error)) {
      return false;
    }
    coverage_->Refresh();
    return true;
  }
  stats_.infrastructure_failures++;
  return false;
}

bool ScriptRunner::Run(std::string_view script, Result* result,
                       std::string* error) {
  return Run(script, options_.timeout_us, result, error);
}

bool ScriptRunner::Run(std::string_view script, uint64_t timeout_us,
                       Result* result, std::string* error) {
  *result = Result();
  coverage_->ClearBitmap();
  if (!ExecuteWithRetry(script, timeout_us, &result->execution, error)) {
    return false;
  }
  Account(result->execution);
  result->edges_hit = coverage_->CountCurrentEdges();
  switch (result->execution.outcome) {
    case Outcome::kSucceeded:
      result->new_edges = coverage_->EvaluateNewEdges();
      break;
    case Outcome::kCrashed:
      result->new_crash_edges = coverage_->EvaluateCrash();
      break;
    case Outcome::kFailed:
    case Outcome::kTimedOut:
      break;
  }
  return true;
}

bool ScriptRunner::RunWithoutEvaluation(std::string_view script,
                                        uint64_t timeout_us,
                                        Execution* execution,
                                        std::string* error) {
  coverage_->ClearBitmap();
  if (!ExecuteWithRetry(script, timeout_us, execution, error)) {
    return false;
  }
  Account(*execution);
  return true;
}

}  // namespace redline
