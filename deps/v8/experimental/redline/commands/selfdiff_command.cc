// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Runs `SelfDiff` as a separate worker process that watches a corpus directory.

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "experimental/redline/base/file_util.h"
#include "experimental/redline/base/flags.h"
#include "experimental/redline/base/json.h"
#include "experimental/redline/base/json_parser.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/base/time_util.h"
#include "experimental/redline/commands/command.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/engine/d8_flags.h"
#include "experimental/redline/engine/flag_minimizer.h"
#include "experimental/redline/engine/fuzzer.h"
#include "experimental/redline/engine/prelude.h"
#include "experimental/redline/exec/execution.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/exec/target_options.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/self_diff.h"

namespace redline {

namespace {

constexpr char kLog[] = "selfdiff";
// Cap memory of the in-memory ring of pure programs in long watch runs.
constexpr size_t kMaxPureCorpus = 20000;
// Retries for an unreadable or truncated file before waiting for a stamp edit.
constexpr int kMaxDeferredRetries = 2;
// Stop the command after this many consecutive target failures on one worker.
constexpr int kMaxConsecutiveFailures = 10;
// Polling interval for new corpus files while workers are busy.
constexpr uint64_t kWatchScanIntervalUs = 2'000'000;
// Shorter polling interval when no pure program is ready to mutate.
constexpr uint64_t kIdleScanIntervalUs = 200'000;
// Separates the d8-flag RNG stream from the harness and mutation RNG stream.
constexpr uint64_t kFlagsSeedSalt = 0x464c414753313233ull;
constexpr const char* kLightMutatorNames[] = {
    "Input", "Operation", "Expression", "PropertyAccessor", "Call",
};

enum class SelfDiffPhase : uint8_t {
  kSweep,
  kMutate,
};

const char* SelfDiffPhaseName(SelfDiffPhase phase) {
  switch (phase) {
    case SelfDiffPhase::kSweep:
      return "sweep";
    case SelfDiffPhase::kMutate:
      return "mutate";
  }
  return "";
}

const char kUsage[] =
    "usage: redline selfdiff --d8=PATH --corpus=DIR[,DIR...] --out=DIR "
    "[options]\n"
    "\n"
    "Sweeps JavaScript corpus files with SelfDiff harnesses in separate\n"
    "target processes. With --duration=SEC, watches --corpus for new files\n"
    "and mutates pure corpus programs between sweeps.\n"
    "\n"
    "options:\n"
    "  --corpus=DIR[,DIR...]    corpus directories to sweep (repeatable)\n"
    "  --out=DIR                output directory for events.jsonl and "
    "selfdiff/\n"
    "  --preset=NAME|FILE       load d8 flags and tunables from a preset\n"
    "  --prelude=default|FILE|none  JS prepended to each script (default:\n"
    "                           default)\n"
    "  --randomize-d8-flags     give each new d8 process random extra flags\n"
    "  --no-randomize-d8-flags  disable random extra d8 flags\n"
    "  --d8-flag-profile=NAME   maglev (default), turbolev, runtime,\n"
    "                           fuzzilli or fuzzilli-wasm\n"
    "  --d8-trials=PATH         clusterfuzz_trials_config.json for random\n"
    "                           flags\n"
    "  --jobs=N                 worker threads, one d8 each (default 1)\n"
    "  --seed=S                 random seed (default 1)\n"
    "  --duration=SEC           0 sweeps the current corpus and exits. Above "
    "0\n"
    "                           watches and mutates for SEC seconds "
    "(default 0)\n"
    "  --sweep-trials=N         SelfDiff attempts per new corpus file "
    "(default 4)\n"
    "  --mutate-pure            mutate pure programs when queue is empty\n"
    "                           (default true when --duration > 0)\n"
    "  --no-mutate-pure         only sweep corpus files, do not mutate pure\n"
    "                           programs\n"
    "  --stats-interval=SEC     write stats every SEC seconds (default 60)\n"
    "  --timeout-ms=N           per-execution timeout in ms (default 400)\n"
    "  --tunable=NAME=V,...     set tunables, for example\n"
    "                           selfdiff.max_saved=500\n"
    "  --no-introspect          do not enumerate target globals at startup\n"
    "  --quiet                  suppress periodic stats lines on stderr\n";

bool FlagBoolValue(std::string_view arg, bool default_value) {
  const size_t eq = arg.find('=');
  if (eq == std::string_view::npos) {
    return default_value;
  }
  const std::string_view value = arg.substr(eq + 1);
  const bool is_false = value == "0" || value == "false";
  return default_value ? !is_false : is_false;
}

bool HasAllowNativesArg(const std::vector<std::string>& args) {
  bool natives = false;
  for (const std::string& arg : args) {
    if (IsFlag(arg, "allow-natives-syntax")) {
      natives = FlagBoolValue(arg, true);
    } else if (IsFlag(arg, "no-allow-natives-syntax") ||
               IsFlag(arg, "noallow-natives-syntax")) {
      natives = FlagBoolValue(arg, false);
    }
  }
  return natives;
}

struct FileStamp {
  uint64_t dev = 0;
  uint64_t ino = 0;
  uint64_t size = 0;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  bool operator==(const FileStamp& other) const = default;
};

bool ReadFileStamp(const std::string& path, FileStamp* out) {
  struct stat st = {};
  if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    return false;
  }
  out->dev = static_cast<uint64_t>(st.st_dev);
  out->ino = static_cast<uint64_t>(st.st_ino);
  out->size = static_cast<uint64_t>(st.st_size);
  out->mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
  out->mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
  return true;
}

// Parses a script or a `--bundle` source string into a syntax tree.
std::unique_ptr<fast::Tree> ParseSource(std::string_view source) {
  fast::ParseError error;
  if (fast::StartsWithBundleMarker(source)) {
    return fast::Parser::ParseBundle(source, fast::ParseOptions(), &error);
  }
  return fast::Parser::ParseScript(source, fast::ParseOptions(), &error);
}

// Returns true when `path` is a dotfile, a `.tmp` file or in a hidden
// directory below `root`.
bool IsSkippedCorpusPath(std::string_view path, std::string_view root) {
  const std::string base = BaseName(std::string(path));
  if (base.empty() || base[0] == '.' || base.ends_with(".tmp")) {
    return true;
  }
  while (root.size() > 1 && root.back() == '/') {
    root.remove_suffix(1);
  }
  if (!path.starts_with(root)) {
    return false;
  }
  std::string_view rel = path;
  rel.remove_prefix(root.size());
  while (!rel.empty() && rel.front() == '/') {
    rel.remove_prefix(1);
  }
  size_t pos = 0;
  while (pos < rel.size()) {
    const size_t slash = rel.find('/', pos);
    const std::string_view part = slash == std::string_view::npos
                                      ? rel.substr(pos)
                                      : rel.substr(pos, slash - pos);
    if (!part.empty() && part[0] == '.') {
      return true;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1;
  }
  return false;
}

std::string JoinArgs(const std::vector<std::string>& args) {
  std::string out;
  for (const std::string& arg : args) {
    if (!out.empty()) {
      out += ' ';
    }
    out += arg;
  }
  return out;
}

struct SelfDiffOptions {
  FuzzConfig fuzz;
  std::vector<std::string> corpus_dirs;
  int sweep_trials = 4;
  bool mutate_pure = false;
};

struct SelfDiffStats {
  std::atomic<uint64_t> executions{0};
  std::atomic<uint64_t> sweep_files_seen{0};
  std::atomic<uint64_t> sweep_files_pure{0};
  std::atomic<uint64_t> sweep_executions{0};
  std::atomic<uint64_t> mutate_executions{0};
  std::atomic<uint64_t> succeeded{0};
  std::atomic<uint64_t> failed{0};
  std::atomic<uint64_t> invalid{0};
  std::atomic<uint64_t> timed_out{0};
  std::atomic<uint64_t> crashed{0};
  std::atomic<uint64_t> infrastructure_failures{0};
  std::atomic<uint64_t> outcomes[kNumSelfDiffOutcomes] = {};
  std::atomic<uint64_t> unopt_diff{0};
  std::atomic<uint64_t> rejected{0};
  std::atomic<uint64_t> known_diff{0};
  std::atomic<uint64_t> saved{0};
};

class SelfDiffSession;

class SelfDiffWorker {
 public:
  SelfDiffWorker(SelfDiffSession* session, int id, uint64_t seed)
      : session_(session),
        id_(id),
        rng_(seed * 0x9E3779B97F4A7C15ull + static_cast<uint64_t>(id) + 1),
        flags_rng_(
            (seed * 0x9E3779B97F4A7C15ull + static_cast<uint64_t>(id) + 1) ^
            kFlagsSeedSalt) {}

  bool Start(std::string* error);
  bool Introspect(std::string* json, std::string* error);
  void Launch() {
    thread_ = std::thread([this] { Run(); });
  }
  void Join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  void Run();
  void SweepFile(const std::string& path);
  void MutatePureOnce();
  void ExecuteAndRecord(fast::Tree* tree, const std::string& source,
                        SelfDiffPhase phase);
  void SleepIdle();

  SelfDiffSession* session_;
  int id_;
  Random rng_;
  Random flags_rng_;
  std::unique_ptr<MutatorSet> mutators_;
  std::vector<Mutator*> light_mutators_;
  std::unique_ptr<GeneratorSet> generators_;
  std::unique_ptr<ScriptRunner> runner_;
  std::thread thread_;
  bool next_maglev_ = true;
  int consecutive_failures_ = 0;
};

class SelfDiffSession {
 public:
  explicit SelfDiffSession(SelfDiffOptions options)
      : options_(std::move(options)) {}

  bool Initialize(std::string* error);
  int Run();

  void RequestStop() { stop_.store(true, std::memory_order_release); }
  void Fail(const std::string& message) {
    {
      std::scoped_lock<std::mutex> lock(failure_mutex_);
      if (failure_.empty()) {
        failure_ = message;
      }
    }
    failed_.store(true, std::memory_order_release);
    RequestStop();
    {
      std::scoped_lock<std::mutex> lock(done_mutex_);
      done_cv_.notify_all();
    }
  }
  bool ShouldStop() const {
    if (stop_.load(std::memory_order_acquire)) {
      return true;
    }
    if (options_.fuzz.duration_sec > 0.0 &&
        clock_.ElapsedSeconds() >= options_.fuzz.duration_sec) {
      return true;
    }
    return false;
  }

  const SelfDiffOptions& options() const { return options_; }
  const FuzzConfig& fuzz() const { return options_.fuzz; }
  const Environment* env() const { return env_; }
  SelfDiffStats& stats() { return stats_; }
  bool respawn_after_isolate_mutation() const {
    return respawn_after_isolate_mutation_;
  }
  bool prelude_mutates_isolate() const { return prelude_mutates_isolate_; }

  std::string ScriptFor(std::string_view source) const {
    return ScriptWithPrelude(options_.fuzz.prelude, on_demand_prelude_.get(),
                             source);
  }

  std::vector<std::string> DrawD8Flags(Random& rng) {
    D8FlagProfile profile = D8FlagProfile::kMaglev;
    ParseD8FlagProfile(options_.fuzz.d8_flag_profile, &profile);
    const std::vector<std::string>& fixed = options_.fuzz.target.args;
    std::vector<std::string> flags = RandomD8Flags(rng, profile, fixed);
    if (!options_.fuzz.d8_trial_list.empty()) {
      AddD8Trials(rng, options_.fuzz.d8_trial_list, fixed, &flags);
    }
    flag_blacklist_.Filter(&flags);
    RemoveFixedD8Flags(&flags, fixed);
    return flags;
  }

  void RecordSpawn(const std::vector<std::string>& args, bool started) {
    if (flag_blacklist_.RecordSpawn(args, started)) {
      std::string blocked;
      for (const std::string& name : flag_blacklist_.Blocked()) {
        blocked += blocked.empty() ? name : " " + name;
      }
      REDLINE_WARN(kLog, "blocked d8 flags for this run: %s", blocked.c_str());
    }
  }

  // Scans `--corpus` directories after `min_interval_us` passes since the last
  // scan. Queues new `.js` files, changed files, and deferred files up to
  // `kMaxDeferredRetries` times.
  size_t ScanCorpus(uint64_t min_interval_us) {
    std::scoped_lock<std::mutex> scan_lock(scan_mutex_);
    const uint64_t now = MonotonicNowUs();
    if (min_interval_us > 0 && last_scan_us_ != 0 &&
        now - last_scan_us_ < min_interval_us) {
      return 0;
    }
    last_scan_us_ = now;
    std::vector<std::pair<std::string, FileStamp>> found;
    for (const std::string& dir : options_.corpus_dirs) {
      for (const std::string& path : ListFiles(dir, ".js")) {
        if (IsSkippedCorpusPath(path, dir)) {
          continue;
        }
        FileStamp stamp;
        if (ReadFileStamp(path, &stamp)) {
          found.emplace_back(path, stamp);
        }
      }
    }
    if (found.empty()) {
      return 0;
    }
    size_t new_files = 0;
    size_t queued_files = 0;
    {
      std::scoped_lock<std::mutex> lock(queue_mutex_);
      for (auto& [path, stamp] : found) {
        auto [it, inserted] = seen_files_.emplace(path, SeenFile{});
        SeenFile& entry = it->second;
        if (inserted) {
          entry.stamp = stamp;
          entry.queued = true;
          sweep_queue_.push_back(std::move(path));
          new_files++;
          queued_files++;
          continue;
        }
        if (entry.queued) {
          continue;
        }
        if (stamp != entry.stamp) {
          entry.stamp = stamp;
          entry.done = false;
          entry.failed_attempts = 0;
          entry.queued = true;
          sweep_queue_.push_back(std::move(path));
          queued_files++;
        } else if (!entry.done && entry.failed_attempts < kMaxDeferredRetries) {
          entry.queued = true;
          sweep_queue_.push_back(std::move(path));
          queued_files++;
        }
      }
    }
    if (new_files > 0) {
      stats_.sweep_files_seen.fetch_add(new_files, std::memory_order_relaxed);
    }
    return queued_files;
  }

  bool PopSweepFile(std::string* path) {
    std::scoped_lock<std::mutex> lock(queue_mutex_);
    if (sweep_queue_.empty()) {
      return false;
    }
    *path = std::move(sweep_queue_.front());
    sweep_queue_.pop_front();
    return true;
  }

  void MarkSweepDone(const std::string& path, const FileStamp& stamp) {
    std::scoped_lock<std::mutex> lock(queue_mutex_);
    auto it = seen_files_.find(path);
    if (it != seen_files_.end()) {
      it->second.stamp = stamp;
      it->second.done = true;
      it->second.queued = false;
    }
  }

  void MarkSweepDeferred(const std::string& path, const FileStamp& stamp) {
    std::scoped_lock<std::mutex> lock(queue_mutex_);
    auto it = seen_files_.find(path);
    if (it != seen_files_.end()) {
      it->second.stamp = stamp;
      it->second.queued = false;
      it->second.failed_attempts++;
    }
  }

  // Stores an un-instrumented pure program in the bounded `pure_corpus_` ring.
  void AddPureSource(std::string source) {
    std::scoped_lock<std::mutex> lock(pure_mutex_);
    if (pure_corpus_.size() < kMaxPureCorpus) {
      pure_corpus_.push_back(std::move(source));
      pure_write_index_ = pure_corpus_.size() % kMaxPureCorpus;
    } else {
      pure_corpus_[pure_write_index_] = std::move(source);
      pure_write_index_ = (pure_write_index_ + 1) % kMaxPureCorpus;
    }
  }

  // Picks one pure program with a 50% bias toward the newest quarter.
  bool PickPureSource(Random& rng, std::string* source) {
    std::scoped_lock<std::mutex> lock(pure_mutex_);
    const size_t n = pure_corpus_.size();
    if (n == 0) {
      return false;
    }
    size_t index = 0;
    if (rng.Coin()) {
      const size_t recent = std::max<size_t>(1, n / 4);
      const size_t head = n < kMaxPureCorpus ? n : pure_write_index_;
      const size_t offset = rng.Index(recent);
      index = (head + n - 1 - offset) % n;
    } else {
      index = rng.Index(n);
    }
    *source = pure_corpus_[index];
    return true;
  }

  size_t PureCorpusSize() const {
    std::scoped_lock<std::mutex> lock(pure_mutex_);
    return pure_corpus_.size();
  }

  void RecordSelfDiff(int worker_id, fast::Tree* tree,
                      const std::string& source, const std::string& script,
                      const std::string& fuzzout,
                      const std::vector<std::string>& run_args,
                      SelfDiffPhase phase) {
    std::vector<SelfDiffReport> reports;
    uint64_t outcomes[kNumSelfDiffOutcomes] = {};
    uint64_t unopt_diffs = 0;
    ScanSelfDiffOutput(fuzzout, &reports, outcomes, &unopt_diffs);
    for (int i = 0; i < kNumSelfDiffOutcomes; i++) {
      if (outcomes[i] != 0) {
        stats_.outcomes[i].fetch_add(outcomes[i], std::memory_order_relaxed);
      }
    }
    if (unopt_diffs != 0) {
      stats_.unopt_diff.fetch_add(unopt_diffs, std::memory_order_relaxed);
    }
    for (const SelfDiffReport& report : reports) {
      if (!VerifySelfDiffReport(tree, report)) {
        stats_.rejected.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (IsKnownSelfDiff(report)) {
        stats_.known_diff.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      const std::string name = self_diff_claimer_.Claim(report, source);
      if (name.empty()) {
        continue;
      }
      const std::string d8_args = JoinArgs(run_args);
      JsonObject fields;
      fields.Add("fn", report.fn).Add("tier", report.tier);
      fields.Add("kind", report.kind);
      fields.Add("ref", report.ref).Add("opt", report.opt);
      fields.Add("d8_args", d8_args);
      const std::string dir = options_.fuzz.out_dir + "/selfdiff";
      const std::string text =
          "// redline selfdiff: " + EscapeCommentLine(fields.ToString()) +
          "\n" + script;
      const std::string final_path = dir + "/" + name;
      const std::string temp_path =
          dir + "/." + name + "." + std::to_string(worker_id) + ".tmp";
      std::string error;
      if (!MakeDirectories(dir, &error)) {
        REDLINE_WARN(kLog, "%s", error.c_str());
        continue;
      }
      if (!WriteStringToFile(temp_path, text, &error)) {
        std::remove(temp_path.c_str());
        REDLINE_WARN(kLog, "%s", error.c_str());
        continue;
      }
      if (std::rename(temp_path.c_str(), final_path.c_str()) != 0) {
        const int rename_errno = errno;
        std::remove(temp_path.c_str());
        REDLINE_WARN(kLog, "cannot rename %s to %s: %s", temp_path.c_str(),
                     final_path.c_str(), strerror(rename_errno));
        continue;
      }
      stats_.saved.fetch_add(1, std::memory_order_relaxed);
      JsonObject event;
      event.Add("event", "selfdiff").Add("file", "selfdiff/" + name);
      event.Add("fn", report.fn).Add("tier", report.tier);
      event.Add("kind", report.kind);
      event.Add("ref", report.ref).Add("opt", report.opt);
      event.Add("worker", worker_id);
      event.Add("phase", SelfDiffPhaseName(phase));
      event.Add("d8_args", d8_args);
      LogEvent(event, /*flush=*/true);
    }
  }

  void OnWorkerDone() {
    if (active_workers_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      std::scoped_lock<std::mutex> lock(done_mutex_);
      done_cv_.notify_all();
    }
  }

  void LogEvent(const JsonObject& event, bool flush = false) {
    JsonObject stamped;
    stamped.Add("t", clock_.ElapsedSeconds());
    std::string line = stamped.ToString();
    const std::string body = event.ToString();
    line.pop_back();
    line += ',';
    line += body.substr(1);
    events_.WriteLine(line);
    if (flush) {
      events_.Flush();
    }
  }

 private:
  void WriteStatsEvent();
  std::string StatusLine() const;

  struct SeenFile {
    FileStamp stamp;
    bool done = false;
    bool queued = false;
    int failed_attempts = 0;
  };

  SelfDiffOptions options_;
  SelfDiffStats stats_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> failed_{false};
  std::mutex failure_mutex_;
  std::string failure_;
  Stopwatch clock_;
  JsonlWriter events_;
  std::unique_ptr<OnDemandPrelude> on_demand_prelude_;
  const Environment* env_ = &Environment::Default();
  std::unique_ptr<Environment> discovered_env_;
  D8FlagBlacklist flag_blacklist_;
  bool respawn_after_isolate_mutation_ = false;
  bool prelude_mutates_isolate_ = false;

  std::mutex scan_mutex_;
  uint64_t last_scan_us_ = 0;

  std::mutex queue_mutex_;
  absl::flat_hash_map<std::string, SeenFile> seen_files_;
  std::deque<std::string> sweep_queue_;

  mutable std::mutex pure_mutex_;
  std::vector<std::string> pure_corpus_;
  size_t pure_write_index_ = 0;

  SelfDiffClaimer self_diff_claimer_;

  std::atomic<int> active_workers_{0};
  std::mutex done_mutex_;
  std::condition_variable done_cv_;
  std::vector<std::unique_ptr<SelfDiffWorker>> workers_;
};

bool SelfDiffWorker::Start(std::string* error) {
  mutators_ = MutatorSet::CreateDefault();
  generators_ = GeneratorSet::CreateDefault();
  light_mutators_.clear();
  for (const char* name : kLightMutatorNames) {
    Mutator* mutator = mutators_->Find(name);
    if (mutator == nullptr) {
      *error = std::string("missing mutator ") + name;
      return false;
    }
    light_mutators_.push_back(mutator);
  }
  TargetOptions target = session_->fuzz().target;
  if (session_->fuzz().randomize_d8_flags) {
    target.random_args = [this] { return session_->DrawD8Flags(flags_rng_); };
    target.spawn_result = [this](const std::vector<std::string>& args,
                                 bool started) {
      session_->RecordSpawn(args, started);
    };
  }
  runner_ = ScriptRunner::Create(target, id_, error);
  if (runner_ == nullptr) {
    return false;
  }
  return runner_->Initialize(error);
}

bool SelfDiffWorker::Introspect(std::string* json, std::string* error) {
  Execution execution;
  const uint64_t timeout_us =
      static_cast<uint64_t>(session_->fuzz().introspect_timeout_ms * 1000.0);
  if (!runner_->RunWithoutEvaluation(Environment::IntrospectionScript(),
                                     timeout_us, &execution, error)) {
    return false;
  }
  if (!execution.succeeded()) {
    *error =
        StringPrintf("introspection script %s", OutcomeName(execution.outcome));
    return false;
  }
  *json = execution.fuzzout;
  return true;
}

void SelfDiffWorker::ExecuteAndRecord(fast::Tree* tree,
                                      const std::string& source,
                                      SelfDiffPhase phase) {
  const std::string script = session_->ScriptFor(source);
  if (script.size() > ReprlChild::kMaxDataSize) {
    REDLINE_VLOG(kLog, "worker %d: skip oversized script (%zu bytes)", id_,
                 script.size());
    return;
  }
  const bool may_mutate_isolate = session_->respawn_after_isolate_mutation() &&
                                  (session_->prelude_mutates_isolate() ||
                                   CallsIsolateMutatingNative(source));
  Execution execution;
  std::string error;
  SelfDiffStats& stats = session_->stats();
  if (!runner_->RunWithoutEvaluation(script, session_->fuzz().target.timeout_us,
                                     &execution, &error)) {
    stats.infrastructure_failures.fetch_add(1, std::memory_order_relaxed);
    if (++consecutive_failures_ >= kMaxConsecutiveFailures) {
      session_->Fail(StringPrintf("worker %d: target keeps failing: %s", id_,
                                  error.c_str()));
    } else {
      REDLINE_WARN(kLog, "worker %d: execution failed: %s", id_, error.c_str());
    }
    return;
  }
  consecutive_failures_ = 0;
  const std::vector<std::string> run_args = runner_->child().CurrentArgs();
  if (may_mutate_isolate && !execution.crashed() && !execution.timed_out()) {
    runner_->child().Kill();
  }
  stats.executions.fetch_add(1, std::memory_order_relaxed);
  if (phase == SelfDiffPhase::kSweep) {
    stats.sweep_executions.fetch_add(1, std::memory_order_relaxed);
  } else {
    stats.mutate_executions.fetch_add(1, std::memory_order_relaxed);
  }
  switch (execution.outcome) {
    case Outcome::kSucceeded:
      stats.succeeded.fetch_add(1, std::memory_order_relaxed);
      break;
    case Outcome::kFailed:
      stats.failed.fetch_add(1, std::memory_order_relaxed);
      if (execution.IsParseError()) {
        stats.invalid.fetch_add(1, std::memory_order_relaxed);
      }
      break;
    case Outcome::kTimedOut:
      stats.timed_out.fetch_add(1, std::memory_order_relaxed);
      break;
    case Outcome::kCrashed:
      stats.crashed.fetch_add(1, std::memory_order_relaxed);
      break;
  }
  if ((execution.outcome == Outcome::kSucceeded ||
       execution.outcome == Outcome::kFailed) &&
      !execution.fuzzout.empty()) {
    session_->RecordSelfDiff(id_, tree, source, script, execution.fuzzout,
                             run_args, phase);
  }
}

void SelfDiffWorker::SweepFile(const std::string& path) {
  FileStamp before_stamp;
  if (!ReadFileStamp(path, &before_stamp)) {
    session_->MarkSweepDeferred(path, FileStamp{});
    return;
  }
  if (before_stamp.size > ReprlChild::kMaxDataSize) {
    REDLINE_VLOG(kLog, "worker %d: skip oversized file %s (%llu bytes)", id_,
                 path.c_str(),
                 static_cast<unsigned long long>(before_stamp.size));
    session_->MarkSweepDone(path, before_stamp);
    return;
  }
  std::string source;
  std::string error;
  if (!ReadFileToString(path, &source, &error) || source.empty()) {
    REDLINE_VLOG(kLog, "worker %d: defer %s: %s", id_, path.c_str(),
                 error.empty() ? "empty file" : error.c_str());
    session_->MarkSweepDeferred(path, before_stamp);
    return;
  }
  if (source.size() > ReprlChild::kMaxDataSize) {
    session_->MarkSweepDone(path, before_stamp);
    return;
  }
  std::unique_ptr<fast::Tree> base_tree = ParseSource(source);
  if (base_tree == nullptr) {
    session_->MarkSweepDeferred(path, before_stamp);
    return;
  }
  if (ExceedsMutantNodeLimit(*base_tree)) {
    session_->MarkSweepDone(path, before_stamp);
    return;
  }
  absl::flat_hash_set<std::string> seen_scripts;
  bool any_instrumented = false;
  const int trials = session_->options().sweep_trials;
  for (int t = 0; t < trials && !session_->ShouldStop(); t++) {
    std::unique_ptr<fast::Tree> tree = base_tree->Copy();
    Builder builder(tree.get(), &rng_, session_->env());
    const SelfDiffTier tier =
        (t % 2) == 0 ? SelfDiffTier::kMaglev : SelfDiffTier::kTopTier;
    if (!InsertSelfDiffHarness(builder, tier)) {
      continue;
    }
    any_instrumented = true;
    const std::string printed = fast::Print(tree->root());
    if (!seen_scripts.insert(printed).second) {
      continue;
    }
    ExecuteAndRecord(tree.get(), printed, SelfDiffPhase::kSweep);
  }
  if (any_instrumented) {
    session_->stats().sweep_files_pure.fetch_add(1, std::memory_order_relaxed);
    session_->AddPureSource(std::move(source));
  }
  session_->MarkSweepDone(path, before_stamp);
}

void SelfDiffWorker::MutatePureOnce() {
  std::string source;
  if (!session_->PickPureSource(rng_, &source)) {
    SleepIdle();
    session_->ScanCorpus(kIdleScanIntervalUs);
    return;
  }
  std::unique_ptr<fast::Tree> tree = ParseSource(source);
  if (tree == nullptr) {
    return;
  }
  const int mutations = static_cast<int>(rng_.Range(1, 2));
  for (int i = 0; i < mutations; i++) {
    std::unique_ptr<fast::Tree> candidate = tree->Copy();
    Mutator* mutator = light_mutators_[rng_.Index(light_mutators_.size())];
    Builder builder(candidate.get(), &rng_, session_->env());
    MutationContext ctx;
    ctx.env = session_->env();
    ctx.generators = generators_.get();
    if (mutator->Mutate(builder, ctx) && !ExceedsMutantNodeLimit(*candidate)) {
      tree = std::move(candidate);
    }
  }
  Builder builder(tree.get(), &rng_, session_->env());
  const SelfDiffTier tier =
      next_maglev_ ? SelfDiffTier::kMaglev : SelfDiffTier::kTopTier;
  next_maglev_ = !next_maglev_;
  if (!InsertSelfDiffHarness(builder, tier)) {
    return;
  }
  const std::string printed = fast::Print(tree->root());
  ExecuteAndRecord(tree.get(), printed, SelfDiffPhase::kMutate);
}

void SelfDiffWorker::SleepIdle() {
  for (int step = 0; step < 4 && !session_->ShouldStop(); step++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

void SelfDiffWorker::Run() {
  const bool watch = session_->fuzz().duration_sec > 0.0;
  while (!session_->ShouldStop()) {
    std::string path;
    if (session_->PopSweepFile(&path)) {
      SweepFile(path);
      continue;
    }
    if (!watch) {
      break;
    }
    if (!session_->options().mutate_pure) {
      SleepIdle();
      session_->ScanCorpus(kIdleScanIntervalUs);
      continue;
    }
    MutatePureOnce();
  }
  runner_.reset();
  session_->OnWorkerDone();
}

bool SelfDiffSession::Initialize(std::string* error) {
  if (!MakeDirectories(options_.fuzz.out_dir, error)) {
    return false;
  }
  if (!events_.Open(options_.fuzz.out_dir + "/events.jsonl",
                    /*truncate=*/true)) {
    *error = "cannot open " + options_.fuzz.out_dir + "/events.jsonl";
    return false;
  }
  on_demand_prelude_ = MakeOnDemandPrelude(options_.fuzz.prelude);
  const Tunable* respawn =
      TunableRegistry::Instance().Find("target.respawn_after_isolate_mutation");
  respawn_after_isolate_mutation_ = respawn != nullptr && (*respawn)() != 0;
  prelude_mutates_isolate_ = CallsIsolateMutatingNative(options_.fuzz.prelude);
  for (int i = 0; i < options_.fuzz.jobs; i++) {
    auto worker = std::make_unique<SelfDiffWorker>(this, i, options_.fuzz.seed);
    if (!worker->Start(error)) {
      *error = StringPrintf("worker %d: %s", i, error->c_str());
      return false;
    }
    workers_.push_back(std::move(worker));
  }
  if (options_.fuzz.introspect && !workers_.empty()) {
    std::string json;
    std::string problem;
    if (!workers_[0]->Introspect(&json, &problem)) {
      REDLINE_WARN(kLog,
                   "environment introspection failed (%s), using built-in "
                   "model only",
                   problem.c_str());
    } else {
      discovered_env_ = Environment::WithDiscovered(json, &problem);
      if (discovered_env_ == nullptr) {
        REDLINE_WARN(kLog,
                     "environment introspection unusable (%s), using built-in "
                     "model only",
                     problem.c_str());
      } else {
        env_ = discovered_env_.get();
        REDLINE_LOG(kLog,
                    "environment: %zu globals/namespaces with %zu members "
                    "discovered",
                    env_->discovered().size(), env_->discovered_member_count());
      }
    }
  }
  ScanCorpus(/*min_interval_us=*/0);
  return true;
}

void SelfDiffSession::WriteStatsEvent() {
  JsonObject event;
  event.Add("event", "stats")
      .Add("executions", stats_.executions.load())
      .Add("sweep_files_seen", stats_.sweep_files_seen.load())
      .Add("sweep_files_pure", stats_.sweep_files_pure.load())
      .Add("sweep_executions", stats_.sweep_executions.load())
      .Add("mutate_executions", stats_.mutate_executions.load())
      .Add("pure_corpus", static_cast<uint64_t>(PureCorpusSize()))
      .Add("succeeded", stats_.succeeded.load())
      .Add("failed", stats_.failed.load())
      .Add("invalid", stats_.invalid.load())
      .Add("timed_out", stats_.timed_out.load())
      .Add("crashed", stats_.crashed.load())
      .Add("infrastructure_failures", stats_.infrastructure_failures.load());
  for (int i = 0; i < kNumSelfDiffOutcomes; i++) {
    const SelfDiffOutcome outcome = static_cast<SelfDiffOutcome>(i);
    event.Add(std::string(outcome == SelfDiffOutcome::kOk ? "selfdiff_"
                                                          : "selfdiff_bail_") +
                  SelfDiffOutcomeName(outcome),
              stats_.outcomes[i].load());
  }
  event.Add("selfdiff_unopt_diff", stats_.unopt_diff.load())
      .Add("selfdiff_rejected", stats_.rejected.load())
      .Add("selfdiff_known_diff", stats_.known_diff.load())
      .Add("selfdiff_saved", stats_.saved.load());
  LogEvent(event, /*flush=*/true);
}

std::string SelfDiffSession::StatusLine() const {
  const double elapsed_s = std::max(0.001, clock_.ElapsedSeconds());
  const uint64_t execs = stats_.executions.load();
  return StringPrintf(
      "%.1fs | execs %llu (%.1f/s) | sweep %llu seen, %llu pure, %llu execs | "
      "mutate %llu execs | pure_corpus %zu | ok %llu fail %llu timeout %llu "
      "crash %llu | diffs %llu (rejected %llu)",
      elapsed_s, static_cast<unsigned long long>(execs),
      static_cast<double>(execs) / elapsed_s,
      static_cast<unsigned long long>(stats_.sweep_files_seen.load()),
      static_cast<unsigned long long>(stats_.sweep_files_pure.load()),
      static_cast<unsigned long long>(stats_.sweep_executions.load()),
      static_cast<unsigned long long>(stats_.mutate_executions.load()),
      PureCorpusSize(),
      static_cast<unsigned long long>(stats_.succeeded.load()),
      static_cast<unsigned long long>(stats_.failed.load()),
      static_cast<unsigned long long>(stats_.timed_out.load()),
      static_cast<unsigned long long>(stats_.crashed.load()),
      static_cast<unsigned long long>(stats_.saved.load()),
      static_cast<unsigned long long>(stats_.rejected.load()));
}

int SelfDiffSession::Run() {
  clock_.Restart();
  {
    JsonObject event;
    event.Add("event", "start")
        .Add("command", "selfdiff")
        .Add("target", options_.fuzz.target.CommandLine())
        .AddArray("corpus", options_.corpus_dirs)
        .Add("jobs", options_.fuzz.jobs)
        .Add("seed", options_.fuzz.seed)
        .Add("duration_sec", options_.fuzz.duration_sec)
        .Add("sweep_trials", options_.sweep_trials)
        .Add("mutate_pure", options_.mutate_pure)
        .Add("timeout_us", options_.fuzz.target.timeout_us)
        .Add("randomize_d8_flags", options_.fuzz.randomize_d8_flags)
        .Add("d8_flag_profile", options_.fuzz.d8_flag_profile)
        .Add("prelude", options_.fuzz.prelude_source)
        .Add("wall_ms", WallClockNowMs());
    LogEvent(event, /*flush=*/true);
  }
  REDLINE_LOG(kLog,
              "%d worker(s), seed %llu, %llu initial file(s), duration %.1fs, "
              "output %s",
              options_.fuzz.jobs,
              static_cast<unsigned long long>(options_.fuzz.seed),
              static_cast<unsigned long long>(stats_.sweep_files_seen.load()),
              options_.fuzz.duration_sec, options_.fuzz.out_dir.c_str());

  active_workers_.store(static_cast<int>(workers_.size()),
                        std::memory_order_release);
  for (auto& worker : workers_) {
    worker->Launch();
  }

  double last_stats_s = 0.0;
  const bool watch = options_.fuzz.duration_sec > 0.0;
  while (!ShouldStop() && active_workers_.load(std::memory_order_acquire) > 0) {
    {
      std::unique_lock<std::mutex> lock(done_mutex_);
      done_cv_.wait_for(lock, std::chrono::milliseconds(200), [this] {
        return ShouldStop() ||
               active_workers_.load(std::memory_order_acquire) == 0;
      });
    }
    if (watch && !ShouldStop()) {
      ScanCorpus(kWatchScanIntervalUs);
    }
    const double now_s = clock_.ElapsedSeconds();
    if (options_.fuzz.stats_interval_sec > 0.0 &&
        now_s - last_stats_s >= options_.fuzz.stats_interval_sec) {
      last_stats_s = now_s;
      WriteStatsEvent();
      if (!options_.fuzz.quiet) {
        REDLINE_LOG(kLog, "%s", StatusLine().c_str());
      }
    }
  }
  stop_.store(true, std::memory_order_release);
  for (auto& worker : workers_) {
    worker->Join();
  }

  WriteStatsEvent();
  const bool failed = failed_.load(std::memory_order_acquire);
  {
    JsonObject event;
    event.Add("event", "end")
        .Add("reason", failed ? "failure" : "stop")
        .Add("elapsed_sec", clock_.ElapsedSeconds());
    LogEvent(event, /*flush=*/true);
  }
  if (!options_.fuzz.quiet) {
    REDLINE_LOG(kLog, "final: %s", StatusLine().c_str());
  }
  if (failed) {
    REDLINE_ERROR(kLog, "%s", failure_.c_str());
    return kExitFailure;
  }
  return kExitOk;
}

std::atomic<SelfDiffSession*> g_session{nullptr};
std::atomic<int> g_interrupts{0};

void HandleInterrupt(int /*signal*/) {
  const int count = g_interrupts.fetch_add(1) + 1;
  if (count >= 2) {
    _exit(130);
  }
  SelfDiffSession* session = g_session.load();
  if (session != nullptr) {
    session->RequestStop();
  }
  const char message[] = "\n[redline] stopping (press Ctrl-C again to abort)\n";
  ssize_t ignored = write(STDERR_FILENO, message, sizeof(message) - 1);
  (void)ignored;
}

// Returns true if `events_path` exists and its first event is not a `start`
// event of `redline selfdiff`. Reads at most 64 KiB of the first line.
bool EventsFileBelongsToOtherCommand(const std::string& events_path) {
  constexpr size_t kMaxEventsHeaderBytes = 64 * 1024;
  FILE* file = std::fopen(events_path.c_str(), "rbe");
  if (file == nullptr) {
    return errno != ENOENT;
  }
  std::string first;
  first.reserve(4096);
  bool saw_newline = false;
  bool read_error = false;
  char chunk[4096];
  while (first.size() <= kMaxEventsHeaderBytes) {
    const size_t want =
        std::min(sizeof(chunk), kMaxEventsHeaderBytes + 1 - first.size());
    const size_t n = std::fread(chunk, 1, want, file);
    if (n == 0) {
      read_error = std::ferror(file) != 0;
      break;
    }
    const void* nl = std::memchr(chunk, '\n', n);
    if (nl != nullptr) {
      first.append(chunk,
                   static_cast<size_t>(static_cast<const char*>(nl) - chunk));
      saw_newline = true;
      break;
    }
    first.append(chunk, n);
  }
  std::fclose(file);
  if (read_error || (!saw_newline && first.size() > kMaxEventsHeaderBytes)) {
    return true;
  }
  JsonValue event;
  std::string parse_error;
  if (!JsonValue::Parse(first, &event, &parse_error) || !event.is_object()) {
    return true;
  }
  return event.GetString("event", "") != "start" ||
         event.GetString("command", "") != "selfdiff";
}

int RunSelfDiff(const Flags& flags) {
  if (!flags.positional().empty()) {
    REDLINE_ERROR(kLog, "Unexpected positional argument '%s'",
                  flags.positional()[0].c_str());
    return kExitUsage;
  }
  const bool has_out = flags.Has("out");
  const bool has_timeout = flags.Has("timeout-ms");

  SelfDiffOptions options;
  options.fuzz.stats_interval_sec = 60.0;
  options.fuzz.seed = 1;
  options.corpus_dirs = flags.GetList("corpus");
  if (options.corpus_dirs.empty()) {
    REDLINE_ERROR(kLog, "No corpus given: pass --corpus=DIR[,DIR...]");
    return kExitUsage;
  }
  options.sweep_trials = static_cast<int>(flags.GetInt("sweep-trials", 4));
  if (options.sweep_trials < 1) {
    REDLINE_ERROR(kLog, "--sweep-trials must be at least 1");
    return kExitUsage;
  }

  std::string error;
  if (!FuzzConfig::Load(flags, &options.fuzz, &error, /*for_run=*/false)) {
    REDLINE_ERROR(kLog, "%s", error.c_str());
    return kExitUsage;
  }
  if (!has_out || options.fuzz.out_dir.empty()) {
    REDLINE_ERROR(kLog, "No output directory given: pass --out=DIR");
    return kExitUsage;
  }
  if (EventsFileBelongsToOtherCommand(options.fuzz.out_dir + "/events.jsonl")) {
    REDLINE_ERROR(kLog,
                  "%s/events.jsonl belongs to another command. Choose a "
                  "separate --out directory.",
                  options.fuzz.out_dir.c_str());
    return kExitUsage;
  }
  for (const std::string& dir : options.corpus_dirs) {
    if (!IsDirectory(dir)) {
      REDLINE_WARN(kLog, "corpus directory does not exist: %s", dir.c_str());
    }
  }
  if (options.fuzz.target.executable.empty()) {
    REDLINE_ERROR(kLog, "No target given: pass --d8=PATH or set $REDLINE_D8");
    return kExitUsage;
  }
  if (access(options.fuzz.target.executable.c_str(), X_OK) != 0) {
    REDLINE_ERROR(kLog, "--d8=%s is not an executable file: %s",
                  options.fuzz.target.executable.c_str(), strerror(errno));
    return kExitUsage;
  }
  if (!HasAllowNativesArg(options.fuzz.target.args)) {
    REDLINE_ERROR(kLog,
                  "redline selfdiff requires --allow-natives-syntax in d8 "
                  "flags");
    return kExitUsage;
  }
  if (!std::isfinite(options.fuzz.duration_sec) ||
      options.fuzz.duration_sec < 0.0) {
    REDLINE_ERROR(kLog, "--duration must be a non-negative number");
    return kExitUsage;
  }
  if (!std::isfinite(options.fuzz.stats_interval_sec) ||
      options.fuzz.stats_interval_sec < 0.0) {
    REDLINE_ERROR(kLog, "--stats-interval must be a non-negative number");
    return kExitUsage;
  }
  if (!has_timeout &&
      options.fuzz.target.timeout_us == static_cast<uint64_t>(500) * 1000) {
    options.fuzz.target.timeout_us = static_cast<uint64_t>(400) * 1000;
  }
  options.mutate_pure =
      flags.GetBool("mutate-pure", options.fuzz.duration_sec > 0.0);

  SelfDiffSession session(std::move(options));
  if (!session.Initialize(&error)) {
    REDLINE_ERROR(kLog, "%s", error.c_str());
    return kExitFailure;
  }

  g_interrupts.store(0);
  g_session.store(&session);
  struct sigaction action = {};
  action.sa_handler = HandleInterrupt;
  struct sigaction prev_int = {};
  struct sigaction prev_term = {};
  sigaction(SIGINT, &action, &prev_int);
  sigaction(SIGTERM, &action, &prev_term);
  const int result = session.Run();
  sigaction(SIGINT, &prev_int, nullptr);
  sigaction(SIGTERM, &prev_term, nullptr);
  g_session.store(nullptr);
  return result;
}

}  // namespace

const Command kSelfDiffCommand = {
    "selfdiff",
    "Sweep a corpus with SelfDiff in separate target processes",
    kUsage,
    RunSelfDiff,
};

}  // namespace redline
