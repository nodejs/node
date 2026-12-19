// Copyright 2010 the V8 project authors. All rights reserved.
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
//
// Tests of the CPU profiler and utilities.

#include "src/profiler/cpu-profiler.h"

#include <array>
#include <limits>
#include <memory>

#include "include/libplatform/v8-tracing.h"
#include "include/v8-fast-api-calls.h"
#include "include/v8-function.h"
#include "include/v8-json.h"
#include "include/v8-locker.h"
#include "include/v8-profiler.h"
#include "src/api/api-inl.h"
#include "src/base/platform/platform.h"
#include "src/base/strings.h"
#include "src/base/unique-array.h"
#include "src/codegen/compilation-cache.h"
#include "src/codegen/source-position-table.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/execution/embedder-state.h"
#include "src/execution/frames-inl.h"
#include "src/execution/frames.h"
#include "src/execution/isolate-inl.h"
#include "src/execution/protectors-inl.h"
#include "src/flags/flags.h"
#include "src/heap/memory-chunk.h"
#include "src/heap/normal-page.h"
#include "src/heap/spaces.h"
#include "src/init/v8.h"
#include "src/libsampler/sampler.h"
#include "src/logging/log.h"
#include "src/objects/abstract-code-inl.h"
#include "src/objects/objects-inl.h"
#include "src/profiler/profiler-listener.h"
#include "src/profiler/symbolizer.h"
#include "src/profiler/tick-sample.h"
#include "src/sandbox/sandboxable-thread.h"
#include "src/snapshot/embedded/embedded-data-inl.h"
#include "src/utils/utils.h"
#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/stacks.h"
#endif  // V8_ENABLE_WEBASSEMBLY
#include "test/common/fast-api-test-helpers.h"
#include "test/common/flag-utils.h"
#include "test/unittests/api/api-test-utils.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/profiler/jsonstream-helper.h"
#include "test/unittests/profiler/profiler-extension.h"
#include "test/unittests/test-utils.h"

#ifdef V8_USE_PERFETTO
#include "protos/perfetto/trace/trace.pb.h"  // nogncheck
#include "src/libplatform/tracing/trace-event-listener.h"
#endif

namespace v8 {
namespace internal {
namespace cpu_profiler_unittest {
namespace {

void AddGlobalFunction(v8::Local<v8::Context> env, const char* name,
                       v8::FunctionCallback callback) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate, callback);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env).ToLocalChecked();
  func->SetName(v8_str(name));
  env->Global()->Set(env, v8_str(name), func).FromJust();
}

using CpuProfilerTest =
    WithProfilerExtensionMixin<WithIsolateScopeMixin<WithIsolateMixin<
        WithDefaultPlatformMixin<WithSaveFlagsMixin<::testing::Test>>>>>;

using CpuProfilerUninitializedTest = WithProfilerExtensionMixin<
    WithDefaultPlatformMixin<WithSaveFlagsMixin<::testing::Test>>>;

// Helper methods

void CollectSample(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::CpuProfiler::CollectSample(info.GetIsolate());
}

void InstallCollectSampleFunction(v8::Local<v8::Context> env) {
  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(v8::Isolate::GetCurrent(), CollectSample);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env).ToLocalChecked();
  func->SetName(v8_str("CollectSample"));
  env->Global()->Set(env, v8_str("CollectSample"), func).FromJust();
}

v8::Local<v8::Function> GetFunction(v8::Local<v8::Context> env,
                                    const char* name) {
  return v8::Local<v8::Function>::Cast(
      env->Global()->Get(env, v8_str(name)).ToLocalChecked());
}

size_t offset(const char* src, const char* substring) {
  const char* it = strstr(src, substring);
  CHECK(it);
  return static_cast<size_t>(it - src);
}

template <typename A, typename B>
int dist(A a, B b) {
  return abs(static_cast<int>(a) - static_cast<int>(b));
}

const char* reason(const i::DeoptimizeReason reason) {
  return i::DeoptimizeReasonToString(reason);
}

TEST_F(CpuProfilerTest, StartStop) {
  i::Isolate* isolate = i_isolate();
  CodeEntryStorage storage;
  CpuProfilesCollection profiles(isolate);
  ProfilerCodeObserver code_observer(isolate, storage);
  Symbolizer symbolizer(code_observer.instruction_stream_map());
  std::unique_ptr<ProfilerEventsProcessor> processor(
      new SamplingEventsProcessor(
          isolate, &symbolizer, &code_observer, &profiles,
          v8::base::TimeDelta::FromMicroseconds(100), true,
          /* sample_context_extractor */ nullptr));
  CHECK(processor->Start());
  processor->StopSynchronously();
}

void EnqueueTickSampleEvent(ProfilerEventsProcessor* proc, i::Address frame1,
                            i::Address frame2 = kNullAddress,
                            i::Address frame3 = kNullAddress) {
  v8::internal::TickSample sample;
  sample.pc = reinterpret_cast<void*>(frame1);
  sample.tos = reinterpret_cast<void*>(frame1);
  sample.frames_count = 0;
  if (frame2 != kNullAddress) {
    sample.stack[0] = reinterpret_cast<void*>(frame2);
    sample.frames_count = 1;
  }
  if (frame3 != kNullAddress) {
    sample.stack[1] = reinterpret_cast<void*>(frame3);
    sample.frames_count = 2;
  }
  sample.timestamp = base::TimeTicks::Now();
  proc->AddSample(sample);
}

class TestSetup {
 public:
  TestSetup() : old_flag_prof_browser_mode_(v8_flags.prof_browser_mode) {
    v8_flags.prof_browser_mode.Set(false);
  }

  ~TestSetup() { v8_flags.prof_browser_mode.Set(old_flag_prof_browser_mode_); }

 private:
  bool old_flag_prof_browser_mode_;
};

i::Tagged<i::AbstractCode> CreateCode(i::Isolate* isolate, LocalContext* env) {
  static int counter = 0;
  std::array<char, 256> script;
  std::array<char, 32> name;

  base::SNPrintF(name, "function_%d", ++counter);
  const char* name_start = name.data();
  base::SNPrintF(script,
                 "function %s() {\n"
                 "var counter = 0;\n"
                 "for (var i = 0; i < %d; ++i) counter += i;\n"
                 "return '%s_' + counter;\n"
                 "}\n"
                 "%s();\n",
                 name_start, counter, name_start, name_start);
  CompileRun(script.data());

  i::DirectHandle<i::JSFunction> fun = i::Cast<i::JSFunction>(
      v8::Utils::OpenDirectHandle(*GetFunction(env->local(), name_start)));
  return fun->abstract_code(isolate);
}

TEST_F(CpuProfilerTest, CodeEvents) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::Factory* factory = isolate->factory();
  TestSetup test_setup;

  i::HandleScope scope(isolate);

  i::DirectHandle<i::AbstractCode> aaa_code(CreateCode(isolate, &env), isolate);
  i::DirectHandle<i::AbstractCode> comment_code(CreateCode(isolate, &env),
                                                isolate);
  i::DirectHandle<i::AbstractCode> comment2_code(CreateCode(isolate, &env),
                                                 isolate);
  i::DirectHandle<i::AbstractCode> moved_code(CreateCode(isolate, &env),
                                              isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver code_observer(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer.instruction_stream_map());
  ProfilerEventsProcessor* processor =
      new SamplingEventsProcessor(isolate, symbolizer, &code_observer, profiles,
                                  v8::base::TimeDelta::FromMicroseconds(100),
                                  true, /* sample_context_extractor */ nullptr);
  CHECK(processor->Start());
  ProfilerListener profiler_listener(isolate, processor,
                                     *code_observer.code_entries(),
                                     *code_observer.weak_code_registry());
  CHECK(isolate->logger()->AddListener(&profiler_listener));

  // Enqueue code creation events.
  const char* aaa_str = "aaa";
  i::DirectHandle<i::String> aaa_name =
      factory->NewStringFromAsciiChecked(aaa_str);
  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kFunction,
                                    aaa_code, aaa_name);
  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kBuiltin,
                                    comment_code, "comment");
  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kBuiltin,
                                    comment2_code, "comment2");

  if (IsBytecodeArray(*comment2_code)) {
    profiler_listener.BytecodeMoveEvent(comment2_code->GetBytecodeArray(),
                                        moved_code->GetBytecodeArray());
  } else {
    profiler_listener.CodeMoveEvent(
        comment2_code->GetCode()->instruction_stream(),
        moved_code->GetCode()->instruction_stream());
  }

  // Enqueue a tick event to enable code events processing.
  EnqueueTickSampleEvent(processor, aaa_code->InstructionStart());

  CHECK(isolate->logger()->RemoveListener(&profiler_listener));
  processor->StopSynchronously();

  // Check the state of the symbolizer.
  CodeEntry* aaa = symbolizer->instruction_stream_map()->FindEntry(
      aaa_code->InstructionStart());
  CHECK(aaa);
  CHECK_EQ(0, strcmp(aaa_str, aaa->name()));

  CodeEntry* comment = symbolizer->instruction_stream_map()->FindEntry(
      comment_code->InstructionStart());
  CHECK(comment);
  CHECK_EQ(0, strcmp("comment", comment->name()));

  CHECK(!symbolizer->instruction_stream_map()->FindEntry(
      comment2_code->InstructionStart()));

  CodeEntry* comment2 = symbolizer->instruction_stream_map()->FindEntry(
      moved_code->InstructionStart());
  CHECK(comment2);
  CHECK_EQ(0, strcmp("comment2", comment2->name()));
}

template <typename T>
int CompareProfileNodes(const T* p1, const T* p2) {
  return strcmp((*p1)->entry()->name(), (*p2)->entry()->name());
}

TEST_F(CpuProfilerTest, TickEvents) {
  TestSetup test_setup;
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  i::DirectHandle<i::AbstractCode> frame1_code(CreateCode(isolate, &env),
                                               isolate);
  i::DirectHandle<i::AbstractCode> frame2_code(CreateCode(isolate, &env),
                                               isolate);
  i::DirectHandle<i::AbstractCode> frame3_code(CreateCode(isolate, &env),
                                               isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer->instruction_stream_map());
  ProfilerEventsProcessor* processor = new SamplingEventsProcessor(
      isolate, symbolizer, code_observer, profiles,
      v8::base::TimeDelta::FromMicroseconds(100), true,
      /* sample_context_extractor */ nullptr);
  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging, profiles,
                       symbolizer, processor, code_observer);
  ProfilerId id = profiles->StartProfiling().id;
  CHECK(processor->Start());
  ProfilerListener profiler_listener(isolate, processor,
                                     *code_observer->code_entries(),
                                     *code_observer->weak_code_registry());
  CHECK(isolate->logger()->AddListener(&profiler_listener));

  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kBuiltin,
                                    frame1_code, "bbb");
  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kStub,
                                    frame2_code, "ccc");
  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kBuiltin,
                                    frame3_code, "ddd");

  EnqueueTickSampleEvent(processor, frame1_code->InstructionStart());
  EnqueueTickSampleEvent(
      processor,
      frame2_code->InstructionStart() + frame2_code->InstructionSize() / 2,
      frame1_code->InstructionStart() + frame1_code->InstructionSize() / 2);
  EnqueueTickSampleEvent(processor, frame3_code->InstructionEnd() - 1,
                         frame2_code->InstructionEnd() - 1,
                         frame1_code->InstructionEnd() - 1);

  CHECK(isolate->logger()->RemoveListener(&profiler_listener));
  processor->StopSynchronously();
  CpuProfile* profile = profiles->StopProfiling(id);
  CHECK(profile);

  // Check call trees.
  const std::vector<ProfileNode*>* top_down_root_children =
      profile->top_down()->root()->children();
  CHECK_EQ(1, top_down_root_children->size());
  CHECK_EQ(0, strcmp("bbb", top_down_root_children->back()->entry()->name()));
  const std::vector<ProfileNode*>* top_down_bbb_children =
      top_down_root_children->back()->children();
  CHECK_EQ(1, top_down_bbb_children->size());
  CHECK_EQ(0, strcmp("ccc", top_down_bbb_children->back()->entry()->name()));
  const std::vector<ProfileNode*>* top_down_stub_children =
      top_down_bbb_children->back()->children();
  CHECK_EQ(1, top_down_stub_children->size());
  CHECK_EQ(0, strcmp("ddd", top_down_stub_children->back()->entry()->name()));
  const std::vector<ProfileNode*>* top_down_ddd_children =
      top_down_stub_children->back()->children();
  CHECK(top_down_ddd_children->empty());
}

TEST_F(CpuProfilerTest, CodeMapClearedBetweenProfilesWithLazyLogging) {
  TestSetup test_setup;
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  // This gets logged when the profiler starts up and scans the heap.
  i::DirectHandle<i::AbstractCode> code1(CreateCode(isolate, &env), isolate);

  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging);
  profiler.StartProfiling("");

  CpuProfile* profile = profiler.StopProfiling("");
  CHECK(profile);

  // Check that the code map is empty.
  InstructionStreamMap* instruction_stream_map = profiler.code_map_for_test();
  CHECK_EQ(instruction_stream_map->size(), 0);

  profiler.DeleteProfile(profile);

  // Create code between profiles. This should not be logged yet.
  i::DirectHandle<i::AbstractCode> code2(CreateCode(isolate, &env), isolate);

  CHECK(!instruction_stream_map->FindEntry(code2->InstructionStart()));
}

TEST_F(CpuProfilerTest, CodeMapNotClearedBetweenProfilesWithEagerLogging) {
  TestSetup test_setup;
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  // This gets logged when the profiler starts up and scans the heap.
  i::DirectHandle<i::AbstractCode> code1(CreateCode(isolate, &env), isolate);

  CpuProfiler profiler(isolate, kDebugNaming, kEagerLogging);
  profiler.StartProfiling("");

  CpuProfile* profile = profiler.StopProfiling("");
  CHECK(profile);

  // Check that our code is still in the code map.
  InstructionStreamMap* instruction_stream_map = profiler.code_map_for_test();
  CodeEntry* code1_entry =
      instruction_stream_map->FindEntry(code1->InstructionStart());
  CHECK(code1_entry);
  CHECK_EQ(0, strcmp("function_1", code1_entry->name()));

  profiler.DeleteProfile(profile);

  // We should still have an entry in kEagerLogging mode.
  code1_entry = instruction_stream_map->FindEntry(code1->InstructionStart());
  CHECK(code1_entry);
  CHECK_EQ(0, strcmp("function_1", code1_entry->name()));

  // Create code between profiles. This should be logged too.
  i::DirectHandle<i::AbstractCode> code2(CreateCode(isolate, &env), isolate);
  CHECK(instruction_stream_map->FindEntry(code2->InstructionStart()));

  profiler.StartProfiling("");
  CpuProfile* profile2 = profiler.StopProfiling("");
  CHECK(profile2);

  // Check that we still have code map entries for both code objects.
  code1_entry = instruction_stream_map->FindEntry(code1->InstructionStart());
  CHECK(code1_entry);
  CHECK_EQ(0, strcmp("function_1", code1_entry->name()));
  CodeEntry* code2_entry =
      instruction_stream_map->FindEntry(code2->InstructionStart());
  CHECK(code2_entry);
  CHECK_EQ(0, strcmp("function_2", code2_entry->name()));

  profiler.DeleteProfile(profile2);

  // Check that we still have code map entries for both code objects, even after
  // the last profile is deleted.
  code1_entry = instruction_stream_map->FindEntry(code1->InstructionStart());
  CHECK(code1_entry);
  CHECK_EQ(0, strcmp("function_1", code1_entry->name()));
  code2_entry = instruction_stream_map->FindEntry(code2->InstructionStart());
  CHECK(code2_entry);
  CHECK_EQ(0, strcmp("function_2", code2_entry->name()));
}

// http://crbug/51594
// This test must not crash.
TEST_F(CpuProfilerTest, CrashIfStoppingLastNonExistentProfile) {
  LocalContext env;
  TestSetup test_setup;
  std::unique_ptr<CpuProfiler> profiler(new CpuProfiler(i_isolate()));
  profiler->StartProfiling("1");
  profiler->StopProfiling("2");
  profiler->StartProfiling("1");
  profiler->StopProfiling("");
}

// http://code.google.com/p/v8/issues/detail?id=1398
// Long stacks (exceeding max frames limit) must not be erased.
TEST_F(CpuProfilerTest, Issue1398) {
  TestSetup test_setup;
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  i::DirectHandle<i::AbstractCode> code(CreateCode(isolate, &env), isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer->instruction_stream_map());
  ProfilerEventsProcessor* processor = new SamplingEventsProcessor(
      i_isolate(), symbolizer, code_observer, profiles,
      v8::base::TimeDelta::FromMicroseconds(100), true,
      /* sample_context_extractor */ nullptr);
  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging, profiles,
                       symbolizer, processor, code_observer);
  ProfilerId id = profiles->StartProfiling("").id;
  CHECK(processor->Start());
  ProfilerListener profiler_listener(isolate, processor,
                                     *code_observer->code_entries(),
                                     *code_observer->weak_code_registry());

  profiler_listener.CodeCreateEvent(i::LogEventListener::CodeTag::kBuiltin,
                                    code, "bbb");

  v8::internal::TickSample sample;
  sample.pc = reinterpret_cast<void*>(code->InstructionStart());
  sample.tos = nullptr;
  sample.frames_count = TickSample::kMaxFramesCount;
  for (unsigned i = 0; i < sample.frames_count; ++i) {
    sample.stack[i] = reinterpret_cast<void*>(code->InstructionStart());
  }
  sample.timestamp = base::TimeTicks::Now();
  processor->AddSample(sample);

  processor->StopSynchronously();
  CpuProfile* profile = profiles->StopProfiling(id);
  CHECK(profile);

  unsigned actual_depth = 0;
  const ProfileNode* node = profile->top_down()->root();
  while (!node->children()->empty()) {
    node = node->children()->back();
    ++actual_depth;
  }

  CHECK_EQ(1 + TickSample::kMaxFramesCount, actual_depth);  // +1 for PC.
}

TEST_F(CpuProfilerTest, DeleteAllCpuProfiles) {
  LocalContext env;
  TestSetup test_setup;
  std::unique_ptr<CpuProfiler> profiler(new CpuProfiler(i_isolate()));
  CHECK_EQ(0, profiler->GetProfilesCount());
  profiler->DeleteAllProfiles();
  CHECK_EQ(0, profiler->GetProfilesCount());

  profiler->StartProfiling("1");
  profiler->StopProfiling("1");
  CHECK_EQ(1, profiler->GetProfilesCount());
  profiler->DeleteAllProfiles();
  CHECK_EQ(0, profiler->GetProfilesCount());
  profiler->StartProfiling("1");
  profiler->StartProfiling("2");
  profiler->StopProfiling("2");
  profiler->StopProfiling("1");
  CHECK_EQ(2, profiler->GetProfilesCount());
  profiler->DeleteAllProfiles();
  CHECK_EQ(0, profiler->GetProfilesCount());

  // Test profiling cancellation by the 'delete' command.
  profiler->StartProfiling("1");
  profiler->StartProfiling("2");
  CHECK_EQ(0, profiler->GetProfilesCount());
  profiler->DeleteAllProfiles();
  CHECK_EQ(0, profiler->GetProfilesCount());
}

bool FindCpuProfile(v8::CpuProfiler* v8profiler,
                    const v8::CpuProfile* v8profile) {
  i::CpuProfiler* profiler = reinterpret_cast<i::CpuProfiler*>(v8profiler);
  const i::CpuProfile* profile =
      reinterpret_cast<const i::CpuProfile*>(v8profile);
  int length = profiler->GetProfilesCount();
  for (int i = 0; i < length; i++) {
    if (profile == profiler->GetProfile(i)) return true;
  }
  return false;
}

TEST_F(CpuProfilerTest, DeleteCpuProfile) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(env.isolate());
  i::CpuProfiler* iprofiler = reinterpret_cast<i::CpuProfiler*>(cpu_profiler);

  CHECK_EQ(0, iprofiler->GetProfilesCount());
  v8::Local<v8::String> name1 = v8_str("1");
  cpu_profiler->StartProfiling(name1);
  v8::CpuProfile* p1 = cpu_profiler->StopProfiling(name1);
  CHECK(p1);
  CHECK_EQ(1, iprofiler->GetProfilesCount());
  CHECK(FindCpuProfile(cpu_profiler, p1));
  p1->Delete();
  CHECK_EQ(0, iprofiler->GetProfilesCount());

  v8::Local<v8::String> name2 = v8_str("2");
  cpu_profiler->StartProfiling(name2);
  v8::CpuProfile* p2 = cpu_profiler->StopProfiling(name2);
  CHECK(p2);
  CHECK_EQ(1, iprofiler->GetProfilesCount());
  CHECK(FindCpuProfile(cpu_profiler, p2));
  v8::Local<v8::String> name3 = v8_str("3");
  cpu_profiler->StartProfiling(name3);
  v8::CpuProfile* p3 = cpu_profiler->StopProfiling(name3);
  CHECK(p3);
  CHECK_EQ(2, iprofiler->GetProfilesCount());
  CHECK_NE(p2, p3);
  CHECK(FindCpuProfile(cpu_profiler, p3));
  CHECK(FindCpuProfile(cpu_profiler, p2));
  p2->Delete();
  CHECK_EQ(1, iprofiler->GetProfilesCount());
  CHECK(!FindCpuProfile(cpu_profiler, p2));
  CHECK(FindCpuProfile(cpu_profiler, p3));
  p3->Delete();
  CHECK_EQ(0, iprofiler->GetProfilesCount());
  cpu_profiler->Dispose();
}

TEST_F(CpuProfilerTest, ProfileStartEndTime) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(env.isolate());

  v8::Local<v8::String> profile_name = v8_str("test");
  cpu_profiler->StartProfiling(profile_name);
  const v8::CpuProfile* profile = cpu_profiler->StopProfiling(profile_name);
  CHECK(profile->GetStartTime() <= profile->GetEndTime());
  cpu_profiler->Dispose();
}

class ProfilerHelper {
 public:
  explicit ProfilerHelper(
      const v8::Local<v8::Context>& context,
      v8::CpuProfilingLoggingMode logging_mode = kLazyLogging)
      : context_(context),
        profiler_(v8::CpuProfiler::New(v8::Isolate::GetCurrent(), kDebugNaming,
                                       logging_mode)) {
    i::ProfilerExtension::set_profiler(profiler_);
  }
  ~ProfilerHelper() {
    i::ProfilerExtension::set_profiler(static_cast<CpuProfiler*>(nullptr));
    profiler_->Dispose();
  }

  using ProfilingMode = v8::CpuProfilingMode;

  v8::CpuProfile* Run(
      v8::Local<v8::Function> function, v8::Local<v8::Value> argv[], int argc,
      unsigned min_js_samples = 0, unsigned min_external_samples = 0,
      ProfilingMode mode = ProfilingMode::kLeafNodeLineNumbers,
      unsigned max_samples = v8::CpuProfilingOptions::kNoSampleLimit,
      v8::Local<v8::Context> context = v8::Local<v8::Context>(),
      v8::SampleContextExtractor sample_context_extractor = nullptr);

  v8::CpuProfiler* profiler() { return profiler_; }

 private:
  v8::Local<v8::Context> context_;
  v8::CpuProfiler* profiler_;
};

v8::CpuProfile* ProfilerHelper::Run(
    v8::Local<v8::Function> function, v8::Local<v8::Value> argv[], int argc,
    unsigned min_js_samples, unsigned min_external_samples, ProfilingMode mode,
    unsigned max_samples, v8::Local<v8::Context> context,
    v8::SampleContextExtractor sample_context_extractor) {
  v8::Local<v8::String> profile_name = v8_str("my_profile");

  profiler_->SetSamplingInterval(20);
  profiler_->SetSampleContextExtractor(sample_context_extractor);
  profiler_->StartProfiling(profile_name, {mode, max_samples, 0, context});

  v8::internal::CpuProfiler* iprofiler =
      reinterpret_cast<v8::internal::CpuProfiler*>(profiler_);
  v8::sampler::Sampler* sampler =
      reinterpret_cast<i::SamplingEventsProcessor*>(iprofiler->processor())
          ->sampler();
  sampler->StartCountingSamples();

  do {
    function->Call(context_, context_->Global(), argc, argv).ToLocalChecked();
  } while (sampler->js_sample_count() < min_js_samples ||
           sampler->external_sample_count() < min_external_samples);

  v8::CpuProfile* profile = profiler_->StopProfiling(profile_name);

  CHECK(profile);
  // Dump collected profile to have a better diagnostic in case of failure.
  reinterpret_cast<i::CpuProfile*>(profile)->Print();

  return profile;
}

unsigned TotalHitCount(const v8::CpuProfileNode* node) {
  unsigned hit_count = node->GetHitCount();
  for (int i = 0, count = node->GetChildrenCount(); i < count; ++i) {
    hit_count += TotalHitCount(node->GetChild(i));
  }
  return hit_count;
}

unsigned TotalHitCount(const v8::CpuProfileNode* node,
                       const std::string& name) {
  if (name.compare(node->GetFunctionNameStr()) == 0) return TotalHitCount(node);
  unsigned hit_count = 0;
  for (int i = 0, count = node->GetChildrenCount(); i < count; ++i) {
    hit_count += TotalHitCount(node->GetChild(i), name);
  }
  return hit_count;
}

const v8::CpuProfileNode* FindChild(v8::Local<v8::Context> context,
                                    const v8::CpuProfileNode* node,
                                    const char* name) {
  int count = node->GetChildrenCount();
  v8::Local<v8::String> name_handle = v8_str(name);
  for (int i = 0; i < count; i++) {
    const v8::CpuProfileNode* child = node->GetChild(i);
    if (name_handle->Equals(context, child->GetFunctionName()).FromJust()) {
      return child;
    }
  }
  return nullptr;
}

const v8::CpuProfileNode* FindChild(const v8::CpuProfileNode* node,
                                    const char* name) {
  for (int i = 0, count = node->GetChildrenCount(); i < count; ++i) {
    const v8::CpuProfileNode* child = node->GetChild(i);
    if (strcmp(child->GetFunctionNameStr(), name) == 0) {
      return child;
    }
  }
  return nullptr;
}

const v8::CpuProfileNode* GetChild(v8::Local<v8::Context> context,
                                   const v8::CpuProfileNode* node,
                                   const char* name) {
  const v8::CpuProfileNode* result = FindChild(context, node, name);
  if (!result) FATAL("Failed to GetChild: %s", name);
  return result;
}

void CheckSimpleBranch(v8::Local<v8::Context> context,
                       const v8::CpuProfileNode* node, const char* names[],
                       int length) {
  for (int i = 0; i < length; i++) {
    const char* name = names[i];
    node = GetChild(context, node, name);
  }
}

const ProfileNode* GetSimpleBranch(v8::Local<v8::Context> context,
                                   v8::CpuProfile* profile, const char* names[],
                                   int length) {
  const v8::CpuProfileNode* node = profile->GetTopDownRoot();
  for (int i = 0; i < length; i++) {
    node = GetChild(context, node, names[i]);
  }
  return reinterpret_cast<const ProfileNode*>(node);
}

struct NameLinePair {
  const char* name;
  int line_number;
};

const v8::CpuProfileNode* FindChild(const v8::CpuProfileNode* node,
                                    NameLinePair pair) {
  for (int i = 0, count = node->GetChildrenCount(); i < count; ++i) {
    const v8::CpuProfileNode* child = node->GetChild(i);
    // The name and line number must match, or if the requested line number was
    // -1, then match any function of the same name.
    if (strcmp(child->GetFunctionNameStr(), pair.name) == 0 &&
        (child->GetLineNumber() == pair.line_number ||
         pair.line_number == -1)) {
      return child;
    }
  }
  return nullptr;
}

const v8::CpuProfileNode* GetChild(const v8::CpuProfileNode* node,
                                   NameLinePair pair) {
  const v8::CpuProfileNode* result = FindChild(node, pair);
  if (!result) FATAL("Failed to GetChild: %s:%d", pair.name, pair.line_number);
  return result;
}

void CheckBranch(const v8::CpuProfileNode* node, NameLinePair path[],
                 int length) {
  for (int i = 0; i < length; i++) {
    NameLinePair pair = path[i];
    node = GetChild(node, pair);
  }
}

const char* cpu_profiler_test_source =
    "%NeverOptimizeFunction(loop);\n"
    "%NeverOptimizeFunction(delay);\n"
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(baz);\n"
    "%NeverOptimizeFunction(foo);\n"
    "%NeverOptimizeFunction(start);\n"
    "function loop() {\n"
    "  CollectSample();\n"
    "}\n"
    "function delay() { loop(); }\n"
    "function bar() { delay(); }\n"
    "function baz() { delay(); }\n"
    "function foo() {\n"
    "  delay();\n"
    "  bar();\n"
    "  delay();\n"
    "  baz();\n"
    "}\n"
    "function start() {\n"
    "  foo();\n"
    "}\n";

// Check that the profile tree for the script above will look like the
// following:
//
// [Top down]:
//  1062     0   (root) [-1]
//  1054     0    start [-1]
//  1054     1      foo [-1]
//   265     0        baz [-1]
//   265     1          delay [-1]
//   264   264            loop [-1]
//   525     3        delay [-1]
//   522   522          loop [-1]
//   263     0        bar [-1]
//   263     1          delay [-1]
//   262   262            loop [-1]
//     2     2    (program) [-1]
//     6     6    (garbage collector) [-1]
TEST_F(CpuProfilerTest, CollectCpuProfile) {
  v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(cpu_profiler_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  const v8::CpuProfileNode* foo_node = GetChild(env.local(), start_node, "foo");

  const char* bar_branch[] = {"bar", "delay", "loop"};
  CheckSimpleBranch(env.local(), foo_node, bar_branch, arraysize(bar_branch));
  const char* baz_branch[] = {"baz", "delay", "loop"};
  CheckSimpleBranch(env.local(), foo_node, baz_branch, arraysize(baz_branch));
  const char* delay_branch[] = {"delay", "loop"};
  CheckSimpleBranch(env.local(), foo_node, delay_branch,
                    arraysize(delay_branch));

  profile->Delete();
}

TEST_F(CpuProfilerTest, CollectCpuProfileCallerLineNumbers) {
  v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(cpu_profiler_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(
      function, {}, 0, 0, 0, v8::CpuProfilingMode::kCallerLineNumbers, 0);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(root, {"start", 19});
  const v8::CpuProfileNode* foo_node = GetChild(start_node, {"foo", 20});

  NameLinePair bar_branch[] = {{"bar", 15}, {"delay", 11}, {"loop", 10}};
  CheckBranch(foo_node, bar_branch, arraysize(bar_branch));
  NameLinePair baz_branch[] = {{"baz", 17}, {"delay", 12}, {"loop", 10}};
  CheckBranch(foo_node, baz_branch, arraysize(baz_branch));
  NameLinePair delay_at22_branch[] = {{"delay", 16}, {"loop", 10}};
  CheckBranch(foo_node, delay_at22_branch, arraysize(delay_at22_branch));
  NameLinePair delay_at24_branch[] = {{"delay", 14}, {"loop", 10}};
  CheckBranch(foo_node, delay_at24_branch, arraysize(delay_at24_branch));

  profile->Delete();
}

const char* hot_deopt_no_frame_entry_test_source =
    "%NeverOptimizeFunction(foo);\n"
    "%NeverOptimizeFunction(start);\n"
    "function foo(a, b) {\n"
    "  return a + b;\n"
    "}\n"
    "function start(timeout) {\n"
    "  var start = Date.now();\n"
    "  do {\n"
    "    for (var i = 1; i < 1000; ++i) foo(1, i);\n"
    "    var duration = Date.now() - start;\n"
    "  } while (duration < timeout);\n"
    "  return duration;\n"
    "}\n";

// Check that the profile tree for the script above will look like the
// following:
//
// [Top down]:
//  1062     0  (root) [-1]
//  1054     0    start [-1]
//  1054     1      foo [-1]
//     2     2    (program) [-1]
//     6     6    (garbage collector) [-1]
//
// The test checks no FP ranges are present in a deoptimized function.
// If 'foo' has no ranges the samples falling into the prologue will miss the
// 'start' function on the stack, so 'foo' will be attached to the (root).
TEST_F(CpuProfilerTest, HotDeoptNoFrameEntry) {
  v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  CompileRun(hot_deopt_no_frame_entry_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  int32_t profiling_interval_ms = 200;
  v8::Local<v8::Value> args[] = {
      v8::Integer::New(env.isolate(), profiling_interval_ms)};
  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 1000);
  function->Call(env.local(), env->Global(), arraysize(args), args)
      .ToLocalChecked();

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "foo");

  profile->Delete();
}

TEST_F(CpuProfilerTest, CollectCpuProfileSamplesOrder) {
  // Deopt events trigger slightly-async samples and cause slight out-of-order
  // samples.
#ifdef V8_ENABLE_TURBOFAN
  FLAG_VALUE_SCOPE(turbofan, false);
#endif
#ifdef V8_ENABLE_MAGLEV
  FLAG_VALUE_SCOPE(maglev, false);
#endif
  if (v8_flags.turbofan) return;
  FLAG_SCOPE(allow_natives_syntax);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  // Don't use the native CollectSample helper to avoid subtle sample ordering
  // issues when combining them with the ones from the sampling-thread.
  CompileRun(R"(
    function CollectSample() {
      const timeout = 10;
      const start = Date.now();
      do {
        var duration = Date.now() - start;
      } while (duration < timeout);
      return duration;
    }
  )");
  CompileRun(cpu_profiler_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, {}, 0, 100, 0);

  CHECK_LE(100, profile->GetSamplesCount());
  uint64_t end_time = profile->GetEndTime();
  uint64_t current_time = profile->GetStartTime();
  CHECK_LE(current_time, end_time);
  for (int i = 0; i < profile->GetSamplesCount(); i++) {
    CHECK(profile->GetSample(i));
    uint64_t timestamp = profile->GetSampleTimestamp(i);
    CHECK_LE(current_time, timestamp);
    CHECK_LE(timestamp, end_time);
    current_time = timestamp;
  }

  profile->Delete();
}

const char* cpu_profiler_test_source2 =
    "%NeverOptimizeFunction(loop);\n"
    "%NeverOptimizeFunction(delay);\n"
    "%NeverOptimizeFunction(start);\n"
    "function loop() {}\n"
    "function delay() { loop(); }\n"
    "function start(duration) {\n"
    "  var start = Date.now();\n"
    "  do {\n"
    "    for (var i = 0; i < 10000; ++i) delay();\n"
    "  } while (Date.now() - start < duration);\n"
    "}";

// Check that the profile tree doesn't contain unexpected traces:
//  - 'loop' can be called only by 'delay'
//  - 'delay' may be called only by 'start'
// The profile will look like the following:
//
// [Top down]:
//   135     0   (root) [-1] #1
//   121    72    start [-1] #3
//    49    33      delay [-1] #4
//    16    16        loop [-1] #5
//    14    14    (program) [-1] #2
TEST_F(CpuProfilerTest, SampleWhenFrameIsNotSetup) {
  v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  CompileRun(cpu_profiler_test_source2);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  int32_t duration_ms = 100;
  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), duration_ms)};
  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 1000);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  const v8::CpuProfileNode* delay_node =
      GetChild(env.local(), start_node, "delay");
  GetChild(env.local(), delay_node, "loop");

  profile->Delete();
}

const char* native_accessor_test_source =
    "function start(count) {\n"
    "  for (var i = 0; i < count; i++) {\n"
    "    var o = instance.foo;\n"
    "    instance.foo = o + 1;\n"
    "  }\n"
    "}\n";

// This tag value has been picked arbitrarily between 0 and
// V8_EXTERNAL_POINTER_TAG_COUNT.
constexpr v8::ExternalPointerTypeTag kTestApiCallbacksTag = 19;

class TestApiCallbacks {
 public:
  TestApiCallbacks() : is_warming_up_(false) {}

  static void Getter(v8::Local<v8::Name> name,
                     const v8::PropertyCallbackInfo<v8::Value>& info) {
    TestApiCallbacks* data = FromInfo(info);
    data->CollectSample(info.GetIsolate());
  }

  static void Setter(v8::Local<v8::Name> name, v8::Local<v8::Value> value,
                     const v8::PropertyCallbackInfo<v8::Boolean>& info) {
    TestApiCallbacks* data = FromInfo(info);
    data->CollectSample(info.GetIsolate());
  }

  static void Callback(const v8::FunctionCallbackInfo<v8::Value>& info) {
    TestApiCallbacks* data = FromInfo(info);
    data->CollectSample(info.GetIsolate());
  }

  void set_warming_up(bool value) { is_warming_up_ = value; }

 private:
  void CollectSample(v8::Isolate* isolate) {
    if (is_warming_up_) return;
    v8::CpuProfiler::CollectSample(isolate);
  }

  template <typename T>
  static TestApiCallbacks* FromInfo(const T& info) {
    v8::Local<v8::Data> callback_data = info.Data();
    void* data =
        v8::External::Cast(*callback_data)->Value(kTestApiCallbacksTag);
    return reinterpret_cast<TestApiCallbacks*>(data);
  }

  bool is_warming_up_;
};

// Test that native accessors are properly reported in the CPU profile.
// This test checks the case when the long-running accessors are called
// only once and the optimizer doesn't have chance to change the invocation
// code.
TEST_F(CpuProfilerTest, NativeAccessorUninitializedIC) {
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::HandleScope scope(isolate);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate);
  v8::Local<v8::ObjectTemplate> instance_template =
      func_template->InstanceTemplate();

  TestApiCallbacks accessors;
  v8::Local<v8::External> data =
      v8::External::New(isolate, &accessors, kTestApiCallbacksTag);
  instance_template->SetNativeDataProperty(v8_str("foo"),
                                           &TestApiCallbacks::Getter,
                                           &TestApiCallbacks::Setter, data);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env.local()).ToLocalChecked();
  v8::Local<v8::Object> instance =
      func->NewInstance(env.local()).ToLocalChecked();
  env->Global()->Set(env.local(), v8_str("instance"), instance).FromJust();

  CompileRun(native_accessor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  int32_t repeat_count = 1;
  v8::Local<v8::Value> args[] = {v8::Integer::New(isolate, repeat_count)};
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 0, 100);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "get foo");
  GetChild(env.local(), start_node, "set foo");

  profile->Delete();
}

// Test that native accessors are properly reported in the CPU profile.
// This test makes sure that the accessors are called enough times to become
// hot and to trigger optimizations.
TEST_F(CpuProfilerTest, NativeAccessorMonomorphicIC) {
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::HandleScope scope(isolate);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate);
  v8::Local<v8::ObjectTemplate> instance_template =
      func_template->InstanceTemplate();

  TestApiCallbacks accessors;
  v8::Local<v8::External> data =
      v8::External::New(isolate, &accessors, kTestApiCallbacksTag);
  instance_template->SetNativeDataProperty(v8_str("foo"),
                                           &TestApiCallbacks::Getter,
                                           &TestApiCallbacks::Setter, data);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env.local()).ToLocalChecked();
  v8::Local<v8::Object> instance =
      func->NewInstance(env.local()).ToLocalChecked();
  env->Global()->Set(env.local(), v8_str("instance"), instance).FromJust();

  CompileRun(native_accessor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  {
    // Make sure accessors ICs are in monomorphic state before starting
    // profiling.
    accessors.set_warming_up(true);
    int32_t warm_up_iterations = 3;
    v8::Local<v8::Value> args[] = {
        v8::Integer::New(isolate, warm_up_iterations)};
    function->Call(env.local(), env->Global(), arraysize(args), args)
        .ToLocalChecked();
    accessors.set_warming_up(false);
  }

  int32_t repeat_count = 100;
  v8::Local<v8::Value> args[] = {v8::Integer::New(isolate, repeat_count)};
  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 0, 100);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "get foo");
  GetChild(env.local(), start_node, "set foo");

  profile->Delete();
}

const char* native_method_test_source =
    "function start(count) {\n"
    "  for (var i = 0; i < count; i++) {\n"
    "    instance.fooMethod();\n"
    "  }\n"
    "}\n";

TEST_F(CpuProfilerTest, NativeMethodUninitializedIC) {
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::HandleScope scope(isolate);

  TestApiCallbacks callbacks;
  v8::Local<v8::External> data =
      v8::External::New(isolate, &callbacks, kTestApiCallbacksTag);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate);
  func_template->SetClassName(v8_str("Test_InstanceConstructor"));
  v8::Local<v8::ObjectTemplate> proto_template =
      func_template->PrototypeTemplate();
  v8::Local<v8::Signature> signature =
      v8::Signature::New(isolate, func_template);
  proto_template->Set(
      isolate, "fooMethod",
      v8::FunctionTemplate::New(isolate, &TestApiCallbacks::Callback, data,
                                signature, 0));

  v8::Local<v8::Function> func =
      func_template->GetFunction(env.local()).ToLocalChecked();
  v8::Local<v8::Object> instance =
      func->NewInstance(env.local()).ToLocalChecked();
  env->Global()->Set(env.local(), v8_str("instance"), instance).FromJust();

  CompileRun(native_method_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  int32_t repeat_count = 1;
  v8::Local<v8::Value> args[] = {v8::Integer::New(isolate, repeat_count)};
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 0, 100);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "fooMethod");

  profile->Delete();
}

TEST_F(CpuProfilerTest, NativeMethodMonomorphicIC) {
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::HandleScope scope(isolate);

  TestApiCallbacks callbacks;
  v8::Local<v8::External> data =
      v8::External::New(isolate, &callbacks, kTestApiCallbacksTag);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate);
  func_template->SetClassName(v8_str("Test_InstanceCostructor"));
  v8::Local<v8::ObjectTemplate> proto_template =
      func_template->PrototypeTemplate();
  v8::Local<v8::Signature> signature =
      v8::Signature::New(isolate, func_template);
  proto_template->Set(
      isolate, "fooMethod",
      v8::FunctionTemplate::New(isolate, &TestApiCallbacks::Callback, data,
                                signature, 0));

  v8::Local<v8::Function> func =
      func_template->GetFunction(env.local()).ToLocalChecked();
  v8::Local<v8::Object> instance =
      func->NewInstance(env.local()).ToLocalChecked();
  env->Global()->Set(env.local(), v8_str("instance"), instance).FromJust();

  CompileRun(native_method_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");
  {
    // Make sure method ICs are in monomorphic state before starting
    // profiling.
    callbacks.set_warming_up(true);
    int32_t warm_up_iterations = 3;
    v8::Local<v8::Value> args[] = {
        v8::Integer::New(isolate, warm_up_iterations)};
    function->Call(env.local(), env->Global(), arraysize(args), args)
        .ToLocalChecked();
    callbacks.set_warming_up(false);
  }

  ProfilerHelper helper(env.local());
  int32_t repeat_count = 100;
  v8::Local<v8::Value> args[] = {v8::Integer::New(isolate, repeat_count)};
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 0, 200);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  GetChild(env.local(), root, "start");
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "fooMethod");

  profile->Delete();
}

const char* bound_function_test_source =
    "function foo() {\n"
    "  startProfiling('my_profile');\n"
    "}\n"
    "function start() {\n"
    "  var callback = foo.bind(this);\n"
    "  callback();\n"
    "}";

TEST_F(CpuProfilerTest, BoundFunctionCall) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  CompileRun(bound_function_test_source);
  v8::Local<v8::Function> function = GetFunction(env, "start");

  ProfilerHelper helper(env);
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();

  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  GetChild(env, start_node, "foo");

  profile->Delete();
}

// This tests checks distribution of the samples through the source lines.
void TickLines(bool optimize) {
  if (optimize && !v8_flags.turbofan) return;

#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(optimize);
#ifdef V8_ENABLE_MAGLEV
  // TODO(v8:7700): Also test maglev here.
  v8_flags.maglev.Set(false);
  v8_flags.optimize_on_next_call_optimizes_to_maglev.Set(false);
#endif  // V8_ENABLE_MAGLEV
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)

  LocalContext env;
  i::v8_flags.allow_natives_syntax.Set(true);
  i::Isolate* isolate = env.i_isolate();
  i::Factory* factory = isolate->factory();
  i::HandleScope scope(isolate);
  // Ensure that source positions are collected everywhere.
  isolate->SetIsProfiling(true);

  std::array<char, 512> script;
  std::array<char, 64> prepare_opt;
  std::array<char, 64> optimize_call;

  const char* func_name = "func";
  if (optimize) {
    base::SNPrintF(prepare_opt, "%%PrepareFunctionForOptimization(%s);\n",
                   func_name);
    base::SNPrintF(optimize_call, "%%OptimizeFunctionOnNextCall(%s);\n",
                   func_name);
  } else if (v8_flags.sparkplug) {
    base::SNPrintF(prepare_opt, "%%CompileBaseline(%s);\n", func_name);
    optimize_call[0] = '\0';
  } else {
    prepare_opt[0] = '\0';
    optimize_call[0] = '\0';
  }
  base::SNPrintF(script,
                 "function %s() {\n"
                 "  var n = 0;\n"
                 "  var m = 20;\n"
                 "  while (m > 1) {\n"
                 "    m--;\n"
                 "    n += m * m * m;\n"
                 "  }\n"
                 "}\n"
                 "%s"
                 "%s();\n"
                 "%s"
                 "%s();\n",
                 func_name, prepare_opt.data(), func_name, optimize_call.data(),
                 func_name);

  CompileRun(script.data());

  i::DirectHandle<i::JSFunction> func = i::Cast<i::JSFunction>(
      v8::Utils::OpenDirectHandle(*GetFunction(env.local(), func_name)));
  CHECK(!func->shared().is_null());
  CHECK(!func->shared()->abstract_code(isolate).is_null());
  CHECK(!optimize || func->HasAttachedOptimizedCode(isolate) ||
        !isolate->use_optimizer());
  i::DirectHandle<i::AbstractCode> code(func->abstract_code(isolate), isolate);
  CHECK(!(*code).is_null());
  i::Address code_address = code->InstructionStart();
  CHECK_NE(code_address, kNullAddress);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer->instruction_stream_map());
  ProfilerEventsProcessor* processor = new SamplingEventsProcessor(
      isolate, symbolizer, code_observer, profiles,
      v8::base::TimeDelta::FromMicroseconds(100), true,
      /* sample_context_extractor */ nullptr);
  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging, profiles,
                       symbolizer, processor, code_observer);
  ProfilerId id = profiles->StartProfiling().id;
  // TODO(delphick): Stop using the CpuProfiler internals here: This forces
  // LogCompiledFunctions so that source positions are collected everywhere.
  // This would normally happen automatically with CpuProfiler::StartProfiling
  // but doesn't because it's constructed with a symbolizer and a processor.
  isolate->v8_file_logger()->LogCompiledFunctions();
  CHECK(processor->Start());
  ProfilerListener profiler_listener(isolate, processor,
                                     *code_observer->code_entries(),
                                     *code_observer->weak_code_registry());

  // Enqueue code creation events.
  i::DirectHandle<i::String> str =
      factory->NewStringFromAsciiChecked(func_name);
  int line = 1;
  int column = 1;
  profiler_listener.CodeCreateEvent(
      i::LogEventListener::CodeTag::kFunction, code,
      direct_handle(func->shared(), isolate), str, line, column);

  // Enqueue a tick event to enable code events processing.
  EnqueueTickSampleEvent(processor, code_address);

  processor->StopSynchronously();

  CpuProfile* profile = profiles->StopProfiling(id);
  CHECK(profile);

  // Check the state of the symbolizer.
  CodeEntry* func_entry =
      symbolizer->instruction_stream_map()->FindEntry(code_address);
  CHECK(func_entry);
  CHECK_EQ(0, strcmp(func_name, func_entry->name()));
  const i::SourcePositionTable* line_info = func_entry->line_info();
  CHECK(line_info);
  CHECK_NE(v8::CpuProfileNode::kNoLineNumberInfo,
           line_info->GetSourceLineNumber(100));

  // Check the hit source lines using V8 Public APIs.
  const i::ProfileTree* tree = profile->top_down();
  ProfileNode* root = tree->root();
  CHECK(root);
  ProfileNode* func_node = root->FindChild(func_entry);
  CHECK(func_node);

  // Add 10 faked ticks to source position #5:1.
  int hit_line = 5;
  int hit_col = 1;
  int hit_count = 10;
  for (int i = 0; i < hit_count; i++) {
    func_node->IncrementLineAndColumnTicks({hit_line, hit_col});
  }

  unsigned int line_count = func_node->GetHitLineCount();
  CHECK_EQ(2u, line_count);  // Expect two hit source lines - #1 and #5.
  auto entries =
      base::UniqueArray<v8::CpuProfileNode::LineTick>::NewForOverwrite(
          line_count);
  CHECK(func_node->GetLineTicks(&entries[0], line_count));
  int value = 0;
  for (size_t i = 0; i < entries.size(); i++) {
    if (entries[i].line == hit_line && entries[i].column == hit_col) {
      value = entries[i].hit_count;
      break;
    }
  }
  CHECK_EQ(hit_count, value);
}

TEST_F(CpuProfilerTest, TickLinesBaseline) { TickLines(false); }

TEST_F(CpuProfilerTest, TickLinesOptimized) { TickLines(true); }

const char* call_function_test_source =
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(start);\n"
    "function bar(n) {\n"
    "  var s = 0;\n"
    "  for (var i = 0; i < n; i++) s += i * i * i;\n"
    "  return s;\n"
    "}\n"
    "function start(duration) {\n"
    "  var start = Date.now();\n"
    "  do {\n"
    "    for (var i = 0; i < 100; ++i)\n"
    "      bar.call(this, 1000);\n"
    "  } while (Date.now() - start < duration);\n"
    "}";

// Test that if we sampled thread when it was inside FunctionCall builtin then
// its caller frame will be '(unresolved function)' as we have no reliable way
// to resolve it.
//
// [Top down]:
//    96     0   (root) [-1] #1
//     1     1    (garbage collector) [-1] #4
//     5     0    (unresolved function) [-1] #5
//     5     5      call [-1] #6
//    71    70    start [-1] #3
//     1     1      bar [-1] #7
//    19    19    (program) [-1] #2
TEST_F(CpuProfilerTest, FunctionCallSample) {
  // Skip test if concurrent sparkplug is enabled. The test becomes flaky,
  // since it requires a precise trace.
  if (i::v8_flags.concurrent_sparkplug) return;

  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  // Collect garbage that might have be generated while installing
  // extensions.
  InvokeMajorGC();

  CompileRun(call_function_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  int32_t duration_ms = 100;
  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), duration_ms)};
  v8::CpuProfile* profile = helper.Run(function, args, arraysize(args), 1000);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "bar");

  const v8::CpuProfileNode* unresolved_node =
      FindChild(env.local(), root, i::CodeEntry::kUnresolvedFunctionName);
  CHECK(!unresolved_node || GetChild(env.local(), unresolved_node, "call"));

  profile->Delete();
}

const char* function_apply_test_source =
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(test);\n"
    "%NeverOptimizeFunction(start);\n"
    "function bar() {\n"
    "  CollectSample();\n"
    "}\n"
    "function test() {\n"
    "  bar.apply(this);\n"
    "}\n"
    "function start(duration) {\n"
    "  var start = Date.now();\n"
    "  do {\n"
    "    for (var i = 0; i < 100; ++i) test();\n"
    "  } while (Date.now() - start < duration);\n"
    "}";

// [Top down]:
//    94     0   (root) [-1] #0 1
//     2     2    (garbage collector) [-1] #0 7
//    82    49    start [-1] #16 3
//     1     0      (unresolved function) [-1] #0 8
//     1     1        apply [-1] #0 9
//    32    21      test [-1] #16 4
//     2     2        bar [-1] #16 6
//    10    10    (program) [-1] #0 2
TEST_F(CpuProfilerTest, FunctionApplySample) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(function_apply_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 0);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  const v8::CpuProfileNode* test_node =
      GetChild(env.local(), start_node, "test");
  GetChild(env.local(), test_node, "bar");

  const v8::CpuProfileNode* unresolved_node =
      FindChild(env.local(), start_node, CodeEntry::kUnresolvedFunctionName);
  CHECK(!unresolved_node || GetChild(env.local(), unresolved_node, "apply"));

  profile->Delete();
}

const char* cpu_profiler_deep_stack_test_source =
    "function foo(n) {\n"
    "  if (n)\n"
    "    foo(n - 1);\n"
    "  else\n"
    "    collectSample();\n"
    "}\n"
    "function start() {\n"
    "  startProfiling('my_profile');\n"
    "  foo(250);\n"
    "}\n";

// Check a deep stack
//
// [Top down]:
//    0  (root) 0 #1
//    2    (program) 0 #2
//    0    start 21 #3 no reason
//    0      foo 21 #4 no reason
//    0        foo 21 #5 no reason
//                ....
//    0          foo 21 #254 no reason
TEST_F(CpuProfilerTest, CpuProfileDeepStack) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);

  CompileRun(cpu_profiler_deep_stack_test_source);
  v8::Local<v8::Function> function = GetFunction(env, "start");

  v8::Local<v8::String> profile_name = v8_str("my_profile");
  function->Call(env, env->Global(), 0, nullptr).ToLocalChecked();
  v8::CpuProfile* profile = helper.profiler()->StopProfiling(profile_name);
  CHECK(profile);
  // Dump collected profile to have a better diagnostic in case of failure.
  reinterpret_cast<i::CpuProfile*>(profile)->Print();

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* node = GetChild(env, root, "start");
  for (int i = 0; i <= 250; ++i) {
    node = GetChild(env, node, "foo");
  }
  CHECK(!FindChild(env, node, "foo"));

  profile->Delete();
}

const char* js_native_js_test_source =
    "%NeverOptimizeFunction(foo);\n"
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(start);\n"
    "function foo(n) {\n"
    "  var s = 0;\n"
    "  for (var i = 0; i < n; i++) s += i * i * i;\n"
    "  return s;\n"
    "}\n"
    "function bar() {\n"
    "  foo(1000);\n"
    "}\n"
    "function start() {\n"
    "  CallJsFunction(bar);\n"
    "}";

void CallJsFunction(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Local<v8::Function> function = info[0].As<v8::Function>();
  v8::Local<v8::Value> argv[] = {info[1]};
  function
      ->Call(info.GetIsolate()->GetCurrentContext(), info.This(),
             arraysize(argv), argv)
      .ToLocalChecked();
}

// [Top down]:
//    58     0   (root) #0 1
//     2     2    (program) #0 2
//    56     1    start #16 3
//    55     0      CallJsFunction #0 4
//    55     1        bar #16 5
//    54    54          foo #16 6
TEST_F(CpuProfilerTest, JsNativeJsSample) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate(), CallJsFunction);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env).ToLocalChecked();
  func->SetName(v8_str("CallJsFunction"));
  env->Global()->Set(env, v8_str("CallJsFunction"), func).FromJust();

  CompileRun(js_native_js_test_source);
  v8::Local<v8::Function> function = GetFunction(env, "start");

  ProfilerHelper helper(env);
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 1000);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  const v8::CpuProfileNode* native_node =
      GetChild(env, start_node, "CallJsFunction");
  const v8::CpuProfileNode* bar_node = GetChild(env, native_node, "bar");
  GetChild(env, bar_node, "foo");

  profile->Delete();
}

const char* js_native_js_runtime_js_test_source =
    "%NeverOptimizeFunction(foo);\n"
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(start);\n"
    "function foo(n) {\n"
    "  var s = 0;\n"
    "  for (var i = 0; i < n; i++) s += i * i * i;\n"
    "  return s;\n"
    "}\n"
    "var bound = foo.bind(this);\n"
    "function bar() {\n"
    "  bound(1000);\n"
    "}\n"
    "function start() {\n"
    "  CallJsFunction(bar);\n"
    "}";

// [Top down]:
//    57     0   (root) #0 1
//    55     1    start #16 3
//    54     0      CallJsFunction #0 4
//    54     3        bar #16 5
//    51    51          foo #16 6
//     2     2    (program) #0 2
TEST_F(CpuProfilerTest, JsNativeJsRuntimeJsSample) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate(), CallJsFunction);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env).ToLocalChecked();
  func->SetName(v8_str("CallJsFunction"));
  env->Global()->Set(env, v8_str("CallJsFunction"), func).FromJust();

  CompileRun(js_native_js_runtime_js_test_source);
  ProfilerHelper helper(env);
  v8::Local<v8::Function> function = GetFunction(env, "start");
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 1000);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  const v8::CpuProfileNode* native_node =
      GetChild(env, start_node, "CallJsFunction");
  const v8::CpuProfileNode* bar_node = GetChild(env, native_node, "bar");
  GetChild(env, bar_node, "foo");

  profile->Delete();
}

void CallJsFunction2(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::base::OS::Print("In CallJsFunction2\n");
  CallJsFunction(info);
}

const char* js_native1_js_native2_js_test_source =
    "%NeverOptimizeFunction(foo);\n"
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(start);\n"
    "function foo() {\n"
    "  var s = 0;\n"
    "  for (var i = 0; i < 1000; i++) s += i * i * i;\n"
    "  return s;\n"
    "}\n"
    "function bar() {\n"
    "  CallJsFunction2(foo);\n"
    "}\n"
    "function start() {\n"
    "  CallJsFunction1(bar);\n"
    "}";

// [Top down]:
//    57     0   (root) #0 1
//    55     1    start #16 3
//    54     0      CallJsFunction1 #0 4
//    54     0        bar #16 5
//    54     0          CallJsFunction2 #0 6
//    54    54            foo #16 7
//     2     2    (program) #0 2
TEST_F(CpuProfilerTest, JsNative1JsNative2JsSample) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  v8::Local<v8::Function> func1 =
      v8::FunctionTemplate::New(isolate(), CallJsFunction)
          ->GetFunction(env)
          .ToLocalChecked();
  func1->SetName(v8_str("CallJsFunction1"));
  env->Global()->Set(env, v8_str("CallJsFunction1"), func1).FromJust();

  v8::Local<v8::Function> func2 =
      v8::FunctionTemplate::New(isolate(), CallJsFunction2)
          ->GetFunction(env)
          .ToLocalChecked();
  func2->SetName(v8_str("CallJsFunction2"));
  env->Global()->Set(env, v8_str("CallJsFunction2"), func2).FromJust();

  CompileRun(js_native1_js_native2_js_test_source);

  ProfilerHelper helper(env);
  v8::Local<v8::Function> function = GetFunction(env, "start");
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 1000);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  const v8::CpuProfileNode* native_node1 =
      GetChild(env, start_node, "CallJsFunction1");
  const v8::CpuProfileNode* bar_node = GetChild(env, native_node1, "bar");
  const v8::CpuProfileNode* native_node2 =
      GetChild(env, bar_node, "CallJsFunction2");
  GetChild(env, native_node2, "foo");

  profile->Delete();
}

const char* js_force_collect_sample_source =
    "function start() {\n"
    "  CollectSample();\n"
    "}";

TEST_F(CpuProfilerTest, CollectSampleAPI) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  InstallCollectSampleFunction(env);

  CompileRun(js_force_collect_sample_source);
  ProfilerHelper helper(env);
  v8::Local<v8::Function> function = GetFunction(env, "start");
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 0);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  CHECK_LE(1, start_node->GetChildrenCount());
  GetChild(env, start_node, "CollectSample");

  profile->Delete();
}

const char* js_native_js_runtime_multiple_test_source =
    "%NeverOptimizeFunction(foo);\n"
    "%NeverOptimizeFunction(bar);\n"
    "%NeverOptimizeFunction(start);\n"
    "function foo() {\n"
    "  return Math.sin(Math.random());\n"
    "}\n"
    "var bound = foo.bind(this);\n"
    "function bar() {\n"
    "  return bound();\n"
    "}\n"
    "function start() {\n"
    "  startProfiling('my_profile');\n"
    "  var startTime = Date.now();\n"
    "  do {\n"
    "    CallJsFunction(bar);\n"
    "  } while (Date.now() - startTime < 200);\n"
    "}";

// The test check multiple entrances/exits between JS and native code.
//
// [Top down]:
//    (root) #0 1
//      start #16 3
//        CallJsFunction #0 4
//          bar #16 5
//            foo #16 6
//      (program) #0 2
TEST_F(CpuProfilerTest, JsNativeJsRuntimeJsSampleMultiple) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  v8::Local<v8::FunctionTemplate> func_template =
      v8::FunctionTemplate::New(isolate(), CallJsFunction);
  v8::Local<v8::Function> func =
      func_template->GetFunction(env).ToLocalChecked();
  func->SetName(v8_str("CallJsFunction"));
  env->Global()->Set(env, v8_str("CallJsFunction"), func).FromJust();

  CompileRun(js_native_js_runtime_multiple_test_source);

  ProfilerHelper helper(env);
  v8::Local<v8::Function> function = GetFunction(env, "start");
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 500, 500);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  const v8::CpuProfileNode* native_node =
      GetChild(env, start_node, "CallJsFunction");
  const v8::CpuProfileNode* bar_node = GetChild(env, native_node, "bar");
  GetChild(env, bar_node, "foo");

  profile->Delete();
}

const char* inlining_test_source =
    "var finish = false;\n"
    "function action(n) {\n"
    "  var s = 0;\n"
    "  for (var i = 0; i < n; ++i) s += i*i*i;\n"
    "  if (finish)\n"
    "    startProfiling('my_profile');\n"
    "  return s;\n"
    "}\n"
    "function level3() { return action(100); }\n"
    "function level2() { return level3() * 2; }\n"
    "function level1() { return level2(); }\n"
    "function start() {\n"
    "  var n = 100;\n"
    "  while (--n)\n"
    "    level1();\n"
    "  finish = true;\n"
    "  level1();\n"
    "}"
    "%PrepareFunctionForOptimization(level1);\n"
    "%PrepareFunctionForOptimization(level2);\n"
    "%PrepareFunctionForOptimization(level3);\n"
    "%NeverOptimizeFunction(action);\n"
    "%NeverOptimizeFunction(start);\n"
    "level1();\n"
    "%OptimizeFunctionOnNextCall(level1);\n"
    "%OptimizeFunctionOnNextCall(level2);\n"
    "%OptimizeFunctionOnNextCall(level3);\n";

// The test check multiple entrances/exits between JS and native code.
//
// [Top down]:
//    (root) #0 1
//      start #16 3
//        level1 #0 4
//          level2 #16 5
//            level3 #16 6
//              action #16 7
//      (program) #0 2
TEST_F(CpuProfilerTest, Inlining) {
  if (!v8_flags.turbofan) return;
  if (v8_flags.optimize_on_next_call_optimizes_to_maglev) return;

  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  // Ensure that source positions are collected everywhere.
  i_isolate()->SetIsProfiling(true);

  CompileRun(inlining_test_source);
  v8::Local<v8::Function> function = GetFunction(env, "start");

  v8::Local<v8::String> profile_name = v8_str("my_profile");
  function->Call(env, env->Global(), 0, nullptr).ToLocalChecked();
  v8::CpuProfile* profile = helper.profiler()->StopProfiling(profile_name);
  CHECK(profile);
  // Dump collected profile to have a better diagnostic in case of failure.
  reinterpret_cast<i::CpuProfile*>(profile)->Print();

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  const v8::CpuProfileNode* level1_node = GetChild(env, start_node, "level1");
  const v8::CpuProfileNode* level2_node = GetChild(env, level1_node, "level2");
  const v8::CpuProfileNode* level3_node = GetChild(env, level2_node, "level3");
  GetChild(env, level3_node, "action");

  profile->Delete();
}

const char* inlining_top_level_test_source =
    "function action(n = 100) {\n"
    "  var s = 0;\n"
    "  for (var i = 0; i < n; ++i) s += i*i*i;\n"
    "  collectSample();\n"
    "  return s;\n"
    "}\n"
    "function proxy() { return action(10); }\n"
    "function start() {\n"
    "  proxy();\n"
    "}"
    "%PrepareFunctionForOptimization(action);\n"
    "%PrepareFunctionForOptimization(proxy);\n"
    "%PrepareFunctionForOptimization(start);\n"
    "start();\n"
    "%OptimizeFunctionOnNextCall(action);\n"
    "%OptimizeFunctionOnNextCall(proxy);\n"
    "%OptimizeFunctionOnNextCall(start);\n";

// https://issues.chromium.org/issues/436562902
// The test checks that the inlined stack for an optimized frame (start)
// at the top of the stack is restored correctly
//
// [Top down]:
//     0  (root):0:0 3 0 #1
//     0    start:7:15 0 4 #4
//     0      proxy:6:15 0 4 #5
//    10        action:1:16 0 4 #6
//    23    (program):0:0 3 0 #3
//     0    (idle):0:0 3 0 #2
TEST_F(CpuProfilerTest, InliningTopLevel) {
  if (!v8_flags.turbofan) return;
  if (v8_flags.optimize_on_next_call_optimizes_to_maglev) return;

  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  // Ensure that source positions are collected everywhere.
  i_isolate()->SetIsProfiling(true);

  CompileRun(inlining_top_level_test_source);
  v8::Local<v8::Function> function = GetFunction(env, "start");

  v8::CpuProfile* profile = helper.Run(function, nullptr, 0);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env, root, "start");
  const v8::CpuProfileNode* proxy_node = GetChild(env, start_node, "proxy");
  GetChild(env, proxy_node, "action");

  profile->Delete();
}

const char* inlining_test_source2 = R"(
    function action(n) {
      var s = 0;
      for (var i = 0; i < n; ++i) s += i*i*i;
      return s;
    }
    function level4() {
      action(100);
      return action(100);
    }
    function level3() {
      const a = level4();
      const b = level4();
      return a + b * 1.1;
    }
    function level2() {
      return level3() * 2;
    }
    function level1() {
      action(1);
      action(200);
      action(1);
      return level2();
    }
    function start(n) {
      while (--n)
        level1();
    };
    %NeverOptimizeFunction(action);
    %NeverOptimizeFunction(start);
    %PrepareFunctionForOptimization(level1);
    %PrepareFunctionForOptimization(level2);
    %PrepareFunctionForOptimization(level3);
    %PrepareFunctionForOptimization(level4);
    level1();
    level1();
    %OptimizeFunctionOnNextCall(level1);
    %OptimizeFunctionOnNextCall(level2);
    %OptimizeFunctionOnNextCall(level3);
    %OptimizeFunctionOnNextCall(level4);
    level1();
  )";

// [Top down]:
//     0  (root):0 0 #1
//    13    start:34 6 #3
//              bailed out due to 'Optimization is always disabled'
//    19      level1:36 6 #4
//    16        action:29 6 #14
//                  bailed out due to 'Optimization is always disabled'
//  2748        action:30 6 #10
//                  bailed out due to 'Optimization is always disabled'
//    18        action:31 6 #15
//                  bailed out due to 'Optimization is always disabled'
//     0        level2:32 6 #5
//     0          level3:26 6 #6
//    12            level4:22 6 #11
//  1315              action:17 6 #13
//                        bailed out due to 'Optimization is always disabled'
//  1324              action:18 6 #12
//                        bailed out due to 'Optimization is always disabled'
//    16            level4:21 6 #7
//  1268              action:17 6 #9
//                        bailed out due to 'Optimization is always disabled'
//  1322              action:18 6 #8
//                        bailed out due to 'Optimization is always disabled'
//     2    (program):0 0 #2
TEST_F(CpuProfilerTest, Inlining2) {
  if (!v8_flags.turbofan) return;
  if (v8_flags.optimize_on_next_call_optimizes_to_maglev) return;
  // Skip test if concurrent sparkplug is enabled. The test becomes flaky,
  // since it requires a precise trace.
  if (v8_flags.concurrent_sparkplug) return;

  v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::CpuProfiler::UseDetailedSourcePositionsForProfiling(isolate);
  v8::HandleScope scope(isolate);
  ProfilerHelper helper(env.local());

  CompileRun(inlining_test_source2);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), 20)};
  static const unsigned min_samples = 4000;
  static const unsigned min_ext_samples = 0;
  v8::CpuProfile* profile =
      helper.Run(function, args, arraysize(args), min_samples, min_ext_samples,
                 v8::CpuProfilingMode::kCallerLineNumbers);
  CHECK(profile);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");

  NameLinePair l421_a17[] = {{"level1", 27},
                             {"level2", 23},
                             {"level3", 17},
                             {"level4", 12},
                             {"action", 8}};
  CheckBranch(start_node, l421_a17, arraysize(l421_a17));
  NameLinePair l422_a17[] = {{"level1", 27},
                             {"level2", 23},
                             {"level3", 17},
                             {"level4", 13},
                             {"action", 8}};
  CheckBranch(start_node, l422_a17, arraysize(l422_a17));

  NameLinePair l421_a18[] = {{"level1", 27},
                             {"level2", 23},
                             {"level3", 17},
                             {"level4", 12},
                             {"action", 9}};
  CheckBranch(start_node, l421_a18, arraysize(l421_a18));
  NameLinePair l422_a18[] = {{"level1", 27},
                             {"level2", 23},
                             {"level3", 17},
                             {"level4", 13},
                             {"action", 9}};
  CheckBranch(start_node, l422_a18, arraysize(l422_a18));

  NameLinePair action_direct[] = {{"level1", 27}, {"action", 21}};
  CheckBranch(start_node, action_direct, arraysize(action_direct));

  profile->Delete();
}

const char* cross_script_source_a = R"(





    %NeverOptimizeFunction(action);
    function action(n) {
      var s = 0;
      for (var i = 0; i < n; ++i) s += i*i*i;
      return s;
    }
    function level1() {
      const a = action(1);
      const b = action(200);
      const c = action(1);
      return a + b + c;
    }
  )";

const char* cross_script_source_b = R"(
    %PrepareFunctionForOptimization(start);
    %PrepareFunctionForOptimization(level1);
    start(1);
    start(1);
    %OptimizeFunctionOnNextCall(start);
    %OptimizeFunctionOnNextCall(level1);
    start(1);
    function start(n) {
      while (--n)
        level1();
    };
  )";

TEST_F(CpuProfilerTest, CrossScriptInliningCallerLineNumbers) {
  // Skip test if concurrent sparkplug is enabled. The test becomes flaky,
  // since it requires a precise trace.
  if (i::v8_flags.concurrent_sparkplug) return;

  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::CpuProfiler::UseDetailedSourcePositionsForProfiling(isolate);
  v8::HandleScope scope(isolate);
  ProfilerHelper helper(env.local());

  v8::Local<v8::Script> script_a =
      CompileWithOrigin(cross_script_source_a, "script_a", false);
  v8::Local<v8::Script> script_b =
      CompileWithOrigin(cross_script_source_b, "script_b", false);

  script_a->Run(env.local()).ToLocalChecked();
  script_b->Run(env.local()).ToLocalChecked();

  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), 10)};
  static const unsigned min_samples = 1000;
  static const unsigned min_ext_samples = 0;
  v8::CpuProfile* profile =
      helper.Run(function, args, arraysize(args), min_samples, min_ext_samples,
                 v8::CpuProfilingMode::kCallerLineNumbers);
  CHECK(profile);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  CHECK_EQ(0, strcmp("script_b", start_node->GetScriptResourceNameStr()));

  NameLinePair l19_a10[] = {{"level1", 11}, {"action", 15}};
  CheckBranch(start_node, l19_a10, arraysize(l19_a10));

  const v8::CpuProfileNode* level1_node =
      GetChild(env.local(), start_node, "level1");
  CHECK_EQ(0, strcmp("script_a", level1_node->GetScriptResourceNameStr()));

  const v8::CpuProfileNode* action_node =
      GetChild(env.local(), level1_node, "action");
  CHECK_EQ(0, strcmp("script_a", action_node->GetScriptResourceNameStr()));

  profile->Delete();
}

const char* cross_script_source_c = R"(
    function level3() {
      const a = action(1);
      const b = action(100);
      const c = action(1);
      return a + b + c;
    }
    %NeverOptimizeFunction(action);
    function action(n) {
      CollectSample();
      return n;
    }
  )";

const char* cross_script_source_d = R"(
    function level2() {
      const p = level3();
      const q = level3();
      return p + q;
    }
  )";

const char* cross_script_source_e = R"(
    function level1() {
      return level2() + 1000;
    }
  )";

const char* cross_script_source_f = R"(
    %PrepareFunctionForOptimization(start);
    %PrepareFunctionForOptimization(level1);
    %PrepareFunctionForOptimization(level2);
    %PrepareFunctionForOptimization(level3);
    start(1);
    start(1);
    %OptimizeFunctionOnNextCall(start);
    %OptimizeFunctionOnNextCall(level1);
    %OptimizeFunctionOnNextCall(level2);
    %OptimizeFunctionOnNextCall(level3);
    start(1);
    function start(n) {
      while (--n)
        level1();
    };
  )";

TEST_F(CpuProfilerTest, CrossScriptInliningCallerLineNumbers2) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());
  ProfilerHelper helper(env.local());

  // Install CollectSample callback for more deterministic sampling.
  InstallCollectSampleFunction(env.local());

  v8::Local<v8::Script> script_c =
      CompileWithOrigin(cross_script_source_c, "script_c", false);
  v8::Local<v8::Script> script_d =
      CompileWithOrigin(cross_script_source_d, "script_d", false);
  v8::Local<v8::Script> script_e =
      CompileWithOrigin(cross_script_source_e, "script_e", false);
  v8::Local<v8::Script> script_f =
      CompileWithOrigin(cross_script_source_f, "script_f", false);

  script_c->Run(env.local()).ToLocalChecked();
  script_d->Run(env.local()).ToLocalChecked();
  script_e->Run(env.local()).ToLocalChecked();
  script_f->Run(env.local()).ToLocalChecked();

  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), 10)};
  static const unsigned min_samples = 0;
  static const unsigned min_ext_samples = 0;
  v8::CpuProfile* profile =
      helper.Run(function, args, arraysize(args), min_samples, min_ext_samples,
                 v8::CpuProfilingMode::kCallerLineNumbers);
  CHECK(profile);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  CHECK_EQ(0, strcmp("script_f", start_node->GetScriptResourceNameStr()));

  const v8::CpuProfileNode* level1_node =
      GetChild(env.local(), start_node, "level1");
  CHECK_EQ(0, strcmp("script_e", level1_node->GetScriptResourceNameStr()));

  const v8::CpuProfileNode* level2_node =
      GetChild(env.local(), level1_node, "level2");
  CHECK_EQ(0, strcmp("script_d", level2_node->GetScriptResourceNameStr()));

  const v8::CpuProfileNode* level3_node =
      GetChild(env.local(), level2_node, "level3");
  CHECK_EQ(0, strcmp("script_c", level3_node->GetScriptResourceNameStr()));

  const v8::CpuProfileNode* action_node =
      GetChild(env.local(), level3_node, "action");
  CHECK_EQ(0, strcmp("script_c", action_node->GetScriptResourceNameStr()));

  profile->Delete();
}

// [Top down]:
//     0   (root) #0 1
//     2    (program) #0 2
//     3    (idle) #0 3
TEST_F(CpuProfilerTest, IdleTime) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(env.isolate());

  v8::Local<v8::String> profile_name = v8_str("my_profile");
  cpu_profiler->StartProfiling(profile_name);

  i::Isolate* isolate = i_isolate();
  i::ProfilerEventsProcessor* processor =
      reinterpret_cast<i::CpuProfiler*>(cpu_profiler)->processor();

  processor->AddCurrentStack(true);
  isolate->SetIdle(true);
  for (int i = 0; i < 3; i++) {
    processor->AddCurrentStack(true);
  }
  isolate->SetIdle(false);
  processor->AddCurrentStack(true);

  v8::CpuProfile* profile = cpu_profiler->StopProfiling(profile_name);
  CHECK(profile);
  // Dump collected profile to have a better diagnostic in case of failure.
  reinterpret_cast<i::CpuProfile*>(profile)->Print();

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* program_node =
      GetChild(env.local(), root, CodeEntry::kProgramEntryName);
  CHECK_EQ(0, program_node->GetChildrenCount());
  CHECK_GE(program_node->GetHitCount(), 1u);

  const v8::CpuProfileNode* idle_node =
      GetChild(env.local(), root, CodeEntry::kIdleEntryName);
  CHECK_EQ(0, idle_node->GetChildrenCount());
  CHECK_GE(idle_node->GetHitCount(), 4u);

  profile->Delete();
  cpu_profiler->Dispose();
}

void CheckFunctionDetails(v8::Isolate* isolate, const v8::CpuProfileNode* node,
                          const char* name, const char* script_name,
                          bool is_shared_cross_origin, int script_id, int line,
                          int column, const v8::CpuProfileNode* parent) {
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  CHECK(v8_str(name)->Equals(context, node->GetFunctionName()).FromJust());
  CHECK_EQ(0, strcmp(name, node->GetFunctionNameStr()));
  CHECK(v8_str(script_name)
            ->Equals(context, node->GetScriptResourceName())
            .FromJust());
  CHECK_EQ(0, strcmp(script_name, node->GetScriptResourceNameStr()));
  CHECK_EQ(is_shared_cross_origin, node->IsScriptSharedCrossOrigin());
  CHECK_EQ(script_id, node->GetScriptId());
  CHECK_EQ(line, node->GetLineNumber());
  CHECK_EQ(column, node->GetColumnNumber());
  CHECK_EQ(parent, node->GetParent());
  CHECK_EQ(v8::CpuProfileNode::kScript, node->GetSourceType());
}

TEST_F(CpuProfilerTest, FunctionDetails) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);

  v8::Local<v8::Script> script_a = CompileWithOrigin(
      "%NeverOptimizeFunction(foo);\n"
      "%NeverOptimizeFunction(bar);\n"
      "    function foo\n() { bar(); }\n"
      " function bar() { startProfiling(); }\n",
      "script_a", false);
  script_a->Run(env).ToLocalChecked();
  v8::Local<v8::Script> script_b = CompileWithOrigin(
      "%NeverOptimizeFunction(baz);"
      "\n\n   function baz() { foo(); }\n"
      "\n\nbaz();\n"
      "stopProfiling();\n",
      "script_b", true);
  script_b->Run(env).ToLocalChecked();
  const v8::CpuProfile* profile = i::ProfilerExtension::last_profile;
  reinterpret_cast<const i::CpuProfile*>(profile)->Print();
  // The tree should look like this:
  //  0  (root):0 3 0 #1
  //  0    :0 0 5 #2 script_b:0
  //  0      baz:3 0 5 #3 script_b:3
  //             bailed out due to 'Optimization is always disabled'
  //  0        foo:4 0 4 #4 script_a:4
  //               bailed out due to 'Optimization is always disabled'
  //  0          bar:5 0 4 #5 script_a:5
  //                 bailed out due to 'Optimization is always disabled'
  //  0            startProfiling:0 2 0 #6
  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  CHECK_EQ(root->GetParent(), nullptr);
  const v8::CpuProfileNode* script = GetChild(env, root, "");
  CheckFunctionDetails(isolate(), script, "", "script_b", true,
                       script_b->ScriptId(),
                       v8::CpuProfileNode::kNoLineNumberInfo,
                       CpuProfileNode::kNoColumnNumberInfo, root);
  const v8::CpuProfileNode* baz = GetChild(env, script, "baz");
  CheckFunctionDetails(isolate(), baz, "baz", "script_b", true,
                       script_b->ScriptId(), 3, 16, script);
  const v8::CpuProfileNode* foo = GetChild(env, baz, "foo");
  CheckFunctionDetails(isolate(), foo, "foo", "script_a", false,
                       script_a->ScriptId(), 4, 1, baz);
  const v8::CpuProfileNode* bar = GetChild(env, foo, "bar");
  CheckFunctionDetails(isolate(), bar, "bar", "script_a", false,
                       script_a->ScriptId(), 5, 14, foo);
}

TEST_F(CpuProfilerTest, FunctionDetailsInlining) {
  if (!i_isolate()->use_optimizer()) return;
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);

  // alpha is in a_script, beta in b_script. beta is
  // inlined in alpha, but it should be attributed to b_script.

  v8::Local<v8::Script> script_b = CompileWithOrigin(
      "function beta(k) {\n"
      "  let sum = 2;\n"
      "  for(let i = 0; i < k; i ++) {\n"
      "    sum += i;\n"
      "    sum = sum + 'a';\n"
      "  }\n"
      "  return sum;\n"
      "}\n"
      "\n",
      "script_b", true);

  v8::Local<v8::Script> script_a = CompileWithOrigin(
      "function alpha(p) {\n"
      "  let res = beta(p);\n"
      "  res = res + res;\n"
      "  return res;\n"
      "}\n"
      "let p = 2;\n"
      "\n"
      "\n"
      "// Warm up before profiling or the inlining doesn't happen.\n"
      "%PrepareFunctionForOptimization(alpha);\n"
      "p = alpha(p);\n"
      "p = alpha(p);\n"
      "%OptimizeFunctionOnNextCall(alpha);\n"
      "p = alpha(p);\n"
      "\n"
      "\n"
      "startProfiling();\n"
      "for(let i = 0; i < 10000; i++) {\n"
      "  p = alpha(p);\n"
      "}\n"
      "stopProfiling();\n"
      "\n"
      "\n",
      "script_a", false);

  script_b->Run(env).ToLocalChecked();
  script_a->Run(env).ToLocalChecked();

  const v8::CpuProfile* profile = i::ProfilerExtension::last_profile;
  reinterpret_cast<const i::CpuProfile*>(profile)->Print();
  //   The tree should look like this:
  //  0  (root) 0 #1
  //  5    (program) 0 #6
  //  2     14 #2 script_a:0
  //    ;;; deopted at script_id: 14 position: 299 with reason 'Insufficient
  //    type feedback for call'.
  //  1      alpha 14 #4 script_a:1
  //  9        beta 13 #5 script_b:0
  //  0      startProfiling 0 #3

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  CHECK_EQ(root->GetParent(), nullptr);
  const v8::CpuProfileNode* script = GetChild(env, root, "");
  CheckFunctionDetails(isolate(), script, "", "script_a", false,
                       script_a->ScriptId(),
                       v8::CpuProfileNode::kNoLineNumberInfo,
                       v8::CpuProfileNode::kNoColumnNumberInfo, root);
  const v8::CpuProfileNode* alpha = FindChild(env, script, "alpha");
  // Return early if profiling didn't sample alpha.
  if (!alpha) return;
  CheckFunctionDetails(isolate(), alpha, "alpha", "script_a", false,
                       script_a->ScriptId(), 1, 15, script);
  const v8::CpuProfileNode* beta = FindChild(env, alpha, "beta");
  if (!beta) return;
  CheckFunctionDetails(isolate(), beta, "beta", "script_b", true,
                       script_b->ScriptId(), 1, 14, alpha);
}

const char* pre_profiling_osr_script = R"(
    const kMinIterationDurationMs = 1;
    function whenPass(pass, optDuration) {
      if (pass == 5) startProfiling();
    }
    function hot(optDuration, deoptDuration) {
      %PrepareFunctionForOptimization(hot);
      for (let pass = 0; pass <= optDuration + deoptDuration; pass++) {
        const startTime = Date.now();
        // Let a few passes go by to ensure we have enough feeback info
        if (pass == 3) %OptimizeOsr();
        // Force deoptimization. %DeoptimizeNow and %DeoptimizeFunction don't
        // doptimize OSRs.
        if (pass == optDuration) whenPass = () => {};
        whenPass(pass, optDuration);
        while (Date.now() - startTime < kMinIterationDurationMs) {
          for (let j = 0; j < 1000; j++) {
            x = Math.random() * j;
          }
        }
      }
    }
    function notHot(optDuration, deoptDuration) {
      hot(optDuration, deoptDuration);
      stopProfiling()
    }
  )";

// Testing profiling of OSR code that was OSR optimized before profiling
// started. Currently the behavior is not quite right so we're currently
// testing a deopt event being sent to the sampling thread for a function
// it knows nothing about. This deopt does mean we start getting samples
// for hot so we expect some samples, just fewer than for notHot.
//
// We should get something like:
//     0  (root):0 3 0 #1
//    12    (garbage collector):0 3 0 #5
//     5    notHot:22 0 4 #2
//    85      hot:5 0 4 #6
//     0      whenPass:2 0 4 #3
//     0        startProfiling:0 2 0 #4
//
// But currently get something like:
//     0  (root):0 3 0 #1
//    12    (garbage collector):0 3 0 #5
//    57    notHot:22 0 4 #2
//    33      hot:5 0 4 #6
//     0      whenPass:2 0 4 #3
//     0        startProfiling:0 2 0 #4

TEST_F(CpuProfilerTest, StartProfilingAfterOsr) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  helper.profiler()->SetSamplingInterval(100);
  CompileRun(pre_profiling_osr_script);
  v8::Local<v8::Function> function = GetFunction(env, "notHot");

  int32_t profiling_optimized_ms = 120;
  int32_t profiling_deoptimized_ms = 40;
  v8::Local<v8::Value> args[] = {
      v8::Integer::New(isolate(), profiling_optimized_ms),
      v8::Integer::New(isolate(), profiling_deoptimized_ms)};
  function->Call(env, env->Global(), arraysize(args), args).ToLocalChecked();
  const v8::CpuProfile* profile = i::ProfilerExtension::last_profile;
  CHECK(profile);
  reinterpret_cast<const i::CpuProfile*>(profile)->Print();

  const CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* notHotNode = GetChild(env, root, "notHot");
  const v8::CpuProfileNode* hotNode = GetChild(env, notHotNode, "hot");
  USE(hotNode);
  // If/when OSR sampling is fixed the following CHECK_GT could/should be
  // uncommented and the node = node line deleted.
  // CHECK_GT(hotNode->GetHitCount(), notHotNode->GetHitCount());
}

TEST_F(CpuProfilerTest, DontStopOnFinishedProfileDelete) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  v8::CpuProfiler* profiler = v8::CpuProfiler::New(isolate());
  i::CpuProfiler* iprofiler = reinterpret_cast<i::CpuProfiler*>(profiler);

  CHECK_EQ(0, iprofiler->GetProfilesCount());
  v8::Local<v8::String> outer = v8_str("outer");
  profiler->StartProfiling(outer);
  CHECK_EQ(0, iprofiler->GetProfilesCount());

  v8::Local<v8::String> inner = v8_str("inner");
  profiler->StartProfiling(inner);
  CHECK_EQ(0, iprofiler->GetProfilesCount());

  v8::CpuProfile* inner_profile = profiler->StopProfiling(inner);
  CHECK(inner_profile);
  CHECK_EQ(1, iprofiler->GetProfilesCount());
  inner_profile->Delete();
  inner_profile = nullptr;
  CHECK_EQ(0, iprofiler->GetProfilesCount());

  v8::CpuProfile* outer_profile = profiler->StopProfiling(outer);
  CHECK(outer_profile);
  CHECK_EQ(1, iprofiler->GetProfilesCount());
  outer_profile->Delete();
  outer_profile = nullptr;
  CHECK_EQ(0, iprofiler->GetProfilesCount());
  profiler->Dispose();
}

const char* GetBranchDeoptReason(v8::Local<v8::Context> context,
                                 i::CpuProfile* iprofile, const char* branch[],
                                 int length) {
  v8::CpuProfile* profile = reinterpret_cast<v8::CpuProfile*>(iprofile);
  const ProfileNode* iopt_function = nullptr;
  iopt_function = GetSimpleBranch(context, profile, branch, length);
  if (iopt_function->deopt_infos().size() == 0) {
    iopt_function = iopt_function->parent();
  }
  CHECK_LE(1U, iopt_function->deopt_infos().size());
  return iopt_function->deopt_infos()[0].deopt_reason;
}

// deopt at top function
TEST_F(CpuProfilerTest, CollectDeoptEvents) {
  if (!i_isolate()->use_optimizer()) {
    return;
  }
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  i::CpuProfiler* iprofiler =
      reinterpret_cast<i::CpuProfiler*>(helper.profiler());

  const char opt_source[] =
      "function opt_function%d(value, depth) {\n"
      "  if (depth) return opt_function%d(value, depth - 1);\n"
      "\n"
      "  return  10 / value;\n"
      "}\n"
      "\n";

  for (int i = 0; i < 3; ++i) {
    std::array<char, sizeof(opt_source) + 100> buffer;
    base::SNPrintF(buffer, opt_source, i, i);
    v8::Script::Compile(env, v8_str(buffer.data()))
        .ToLocalChecked()
        ->Run(env)
        .ToLocalChecked();
  }

  const char* source =
      "startProfiling();\n"
      "\n"
      "%PrepareFunctionForOptimization(opt_function0);\n"
      "\n"
      "opt_function0(1, 1);\n"
      "\n"
      "%OptimizeFunctionOnNextCall(opt_function0)\n"
      "\n"
      "opt_function0(1, 1);\n"
      "\n"
      "opt_function0(undefined, 1);\n"
      "\n"
      "%PrepareFunctionForOptimization(opt_function1);\n"
      "\n"
      "opt_function1(1, 1);\n"
      "\n"
      "%OptimizeFunctionOnNextCall(opt_function1)\n"
      "\n"
      "opt_function1(1, 1);\n"
      "\n"
      "opt_function1(NaN, 1);\n"
      "\n"
      "%PrepareFunctionForOptimization(opt_function2);\n"
      "\n"
      "opt_function2(1, 1);\n"
      "\n"
      "%OptimizeFunctionOnNextCall(opt_function2)\n"
      "\n"
      "opt_function2(1, 1);\n"
      "\n"
      "opt_function2(0, 1);\n"
      "\n"
      "stopProfiling();\n"
      "\n";

  v8::Script::Compile(env, v8_str(source))
      .ToLocalChecked()
      ->Run(env)
      .ToLocalChecked();
  i::CpuProfile* iprofile = iprofiler->GetProfile(0);
  iprofile->Print();
  /* The expected profile. Note that the deopt reasons can hang off either of
     the two nodes for each function, depending on the exact timing at runtime.
  [Top down]:
      0  (root) 0 #1
     23     32 #2
      1      opt_function2 31 #7
      1        opt_function2 31 #8
                  ;;; deopted at script_id: 31 position: 106 with reason
  'division by zero'.
      2      opt_function0 29 #3
      4        opt_function0 29 #4
                  ;;; deopted at script_id: 29 position: 108 with reason 'not a
  heap number'.
      0      opt_function1 30 #5
      1        opt_function1 30 #6
                  ;;; deopted at script_id: 30 position: 108 with reason 'lost
  precision or NaN'.
  */

  {
    const char* branch[] = {"", "opt_function0", "opt_function0"};
    const char* deopt_reason =
        GetBranchDeoptReason(env, iprofile, branch, arraysize(branch));
    if (deopt_reason != reason(i::DeoptimizeReason::kNotAHeapNumber) &&
        deopt_reason != reason(i::DeoptimizeReason::kNotASmi)) {
      FATAL("%s", deopt_reason);
    }
  }
  {
    const char* branch[] = {"", "opt_function1", "opt_function1"};
    const char* deopt_reason =
        GetBranchDeoptReason(env, iprofile, branch, arraysize(branch));
    if (deopt_reason != reason(i::DeoptimizeReason::kLostPrecisionOrNaN) &&
        deopt_reason != reason(i::DeoptimizeReason::kNotASmi)) {
      FATAL("%s", deopt_reason);
    }
  }
  {
    const char* branch[] = {"", "opt_function2", "opt_function2"};
    const char* deopt_reason =
        GetBranchDeoptReason(env, iprofile, branch, arraysize(branch));
    if (deopt_reason != reason(i::DeoptimizeReason::kDivisionByZero) &&
        deopt_reason != reason(i::DeoptimizeReason::kNotInt32)) {
      FATAL("%s", deopt_reason);
    }
  }
  iprofiler->DeleteProfile(iprofile);
}

TEST_F(CpuProfilerTest, SourceLocation) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  const char* source =
      "function CompareStatementWithThis() {\n"
      "  if (this === 1) {}\n"
      "}\n"
      "%PrepareFunctionForOptimization(CompareStatementWithThis);\n"
      "CompareStatementWithThis();\n"
      "%OptimizeFunctionOnNextCall(CompareStatementWithThis);\n"
      "CompareStatementWithThis();\n";

  v8::Script::Compile(env.local(), v8_str(source))
      .ToLocalChecked()
      ->Run(env.local())
      .ToLocalChecked();
}

const char* inlined_source =
    "function opt_function(left, right) { var k = left*right; return k + 1; "
    "}\n";
//   0.........1.........2.........3.........4....*....5.........6......*..7

// deopt at the first level inlined function
TEST_F(CpuProfilerTest, DeoptAtFirstLevelInlinedSource) {
  if (!i_isolate()->use_optimizer()) return;
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  i::CpuProfiler* iprofiler =
      reinterpret_cast<i::CpuProfiler*>(helper.profiler());

  //   0.........1.........2.........3.........4.........5.........6.........7
  const char* source =
      "function test(left, right) { return opt_function(left, right); }\n"
      "\n"
      "startProfiling();\n"
      "\n"
      "%EnsureFeedbackVectorForFunction(opt_function);\n"
      "%PrepareFunctionForOptimization(test);\n"
      "\n"
      "test(10, 10);\n"
      "\n"
      "%OptimizeFunctionOnNextCall(test)\n"
      "\n"
      "test(10, 10);\n"
      "\n"
      "test(undefined, 1e9);\n"
      "\n"
      "stopProfiling();\n"
      "\n";

  v8::Local<v8::Script> inlined_script = v8_compile(inlined_source);
  inlined_script->Run(env).ToLocalChecked();
  int inlined_script_id = inlined_script->ScriptId();

  v8::Local<v8::Script> script = v8_compile(source);
  script->Run(env).ToLocalChecked();
  int script_id = script->ScriptId();

  i::CpuProfile* iprofile = iprofiler->GetProfile(0);
  iprofile->Print();
  /* The expected profile output
  [Top down]:
      0  (root) 0 #1
     10     30 #2
      1      test 30 #3
                ;;; deopted at script_id: 29 position: 45 with reason 'not a
  heap number'.
                ;;;     Inline point: script_id 30 position: 36.
      4        opt_function 29 #4
  */
  v8::CpuProfile* profile = reinterpret_cast<v8::CpuProfile*>(iprofile);

  const char* branch[] = {"", "test"};
  const ProfileNode* itest_node =
      GetSimpleBranch(env, profile, branch, arraysize(branch));
  const std::vector<v8::CpuProfileDeoptInfo>& deopt_infos =
      itest_node->deopt_infos();
  CHECK_EQ(1U, deopt_infos.size());

  const v8::CpuProfileDeoptInfo& info = deopt_infos[0];
  CHECK(reason(i::DeoptimizeReason::kNotASmi) == info.deopt_reason ||
        reason(i::DeoptimizeReason::kNotAHeapNumber) == info.deopt_reason);
  CHECK_EQ(2U, info.stack.size());
  CHECK_EQ(inlined_script_id, info.stack[0].script_id);
  CHECK_LE(dist(offset(inlined_source, "*right"), info.stack[0].position), 1);
  CHECK_EQ(script_id, info.stack[1].script_id);
  CHECK_EQ(offset(source, "opt_function(left,"), info.stack[1].position);

  iprofiler->DeleteProfile(iprofile);
}

// deopt at the second level inlined function
TEST_F(CpuProfilerTest, DeoptAtSecondLevelInlinedSource) {
  if (!i_isolate()->use_optimizer()) return;
#ifdef DEBUG
  if (i::v8_flags.turboshaft_verify_load_store_taggedness) {
    // TODO(dmercadier): investigate why this test doesn't work with this flag.
    return;
  }
#endif
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  i::CpuProfiler* iprofiler =
      reinterpret_cast<i::CpuProfiler*>(helper.profiler());

  //   0.........1.........2.........3.........4.........5.........6.........7
  const char* source =
      "function test2(left, right) { return opt_function(left, right); }\n"
      "function test1(left, right) { return test2(left, right); } \n"
      "\n"
      "startProfiling();\n"
      "\n"
      "%EnsureFeedbackVectorForFunction(opt_function);\n"
      "%EnsureFeedbackVectorForFunction(test2);\n"
      "%PrepareFunctionForOptimization(test1);\n"
      "\n"
      "test1(10, 10);\n"
      "\n"
      "%OptimizeFunctionOnNextCall(test1)\n"
      "\n"
      "test1(10, 10);\n"
      "\n"
      "test1(undefined, 1e9);\n"
      "\n"
      "stopProfiling();\n"
      "\n";

  v8::Local<v8::Script> inlined_script = v8_compile(inlined_source);
  inlined_script->Run(env).ToLocalChecked();
  int inlined_script_id = inlined_script->ScriptId();

  v8::Local<v8::Script> script = v8_compile(source);
  script->Run(env).ToLocalChecked();
  int script_id = script->ScriptId();

  i::CpuProfile* iprofile = iprofiler->GetProfile(0);
  iprofile->Print();
  /* The expected profile output
  [Top down]:
      0  (root) 0 #1
     11     30 #2
      1      test1 30 #3
                ;;; deopted at script_id: 29 position: 45 with reason 'not a
  heap number'.
                ;;;     Inline point: script_id 30 position: 37.
                ;;;     Inline point: script_id 30 position: 103.
      1        test2 30 #4
      3          opt_function 29 #5
  */

  v8::CpuProfile* profile = reinterpret_cast<v8::CpuProfile*>(iprofile);

  const char* branch[] = {"", "test1"};
  const ProfileNode* itest_node =
      GetSimpleBranch(env, profile, branch, arraysize(branch));
  const std::vector<v8::CpuProfileDeoptInfo>& deopt_infos =
      itest_node->deopt_infos();
  CHECK_EQ(1U, deopt_infos.size());

  const v8::CpuProfileDeoptInfo info = deopt_infos[0];
  CHECK(reason(i::DeoptimizeReason::kNotASmi) == info.deopt_reason ||
        reason(i::DeoptimizeReason::kNotAHeapNumber) == info.deopt_reason);
  CHECK_EQ(3U, info.stack.size());
  CHECK_EQ(inlined_script_id, info.stack[0].script_id);
  CHECK_LE(dist(offset(inlined_source, "*right"), info.stack[0].position), 1);
  CHECK_EQ(script_id, info.stack[1].script_id);
  CHECK_EQ(offset(source, "opt_function(left,"), info.stack[1].position);
  CHECK_EQ(offset(source, "test2(left, right);"), info.stack[2].position);

  iprofiler->DeleteProfile(iprofile);
}

// deopt in untracked function
TEST_F(CpuProfilerTest, DeoptUntrackedFunction) {
  if (!i_isolate()->use_optimizer()) return;
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);
  ProfilerHelper helper(env);
  i::CpuProfiler* iprofiler =
      reinterpret_cast<i::CpuProfiler*>(helper.profiler());

  //   0.........1.........2.........3.........4.........5.........6.........7
  const char* source =
      "function test(left, right) { return opt_function(left, right); }\n"
      "\n"
      "%EnsureFeedbackVectorForFunction(opt_function);"
      "%PrepareFunctionForOptimization(test);\n"
      "\n"
      "test(10, 10);\n"
      "\n"
      "%OptimizeFunctionOnNextCall(test)\n"
      "\n"
      "test(10, 10);\n"
      "\n"
      "startProfiling();\n"  // profiler started after compilation.
      "\n"
      "test(undefined, 10);\n"
      "\n"
      "stopProfiling();\n"
      "\n";

  v8::Local<v8::Script> inlined_script = v8_compile(inlined_source);
  inlined_script->Run(env).ToLocalChecked();

  v8::Local<v8::Script> script = v8_compile(source);
  script->Run(env).ToLocalChecked();

  i::CpuProfile* iprofile = iprofiler->GetProfile(0);
  iprofile->Print();
  v8::CpuProfile* profile = reinterpret_cast<v8::CpuProfile*>(iprofile);

  const char* branch[] = {"", "test"};
  const ProfileNode* itest_node =
      GetSimpleBranch(env, profile, branch, arraysize(branch));
  CHECK_EQ(0U, itest_node->deopt_infos().size());

  iprofiler->DeleteProfile(iprofile);
}

using v8::platform::tracing::TraceConfig;
#if !defined(V8_USE_PERFETTO)
using v8::platform::tracing::TraceBuffer;
using v8::platform::tracing::TraceObject;
#endif  // !defined(V8_USE_PERFETTO)

#ifdef V8_USE_PERFETTO
class CpuProfilerListener : public platform::tracing::TraceEventListener {
 public:
  void ParseFromArray(const std::vector<char>& array) {
    perfetto::protos::Trace trace;
    CHECK(trace.ParseFromArray(array.data(), static_cast<int>(array.size())));

    for (int i = 0; i < trace.packet_size(); i++) {
      // TODO(petermarshall): ChromeTracePacket instead.
      const perfetto::protos::TracePacket& packet = trace.packet(i);
      ProcessPacket(packet);
    }
  }

  const std::string& result_json() {
    result_json_ += "]";
    return result_json_;
  }
  void Reset() {
    result_json_.clear();
    profile_id_ = 0;
    sequence_state_.clear();
  }

 private:
  void ProcessPacket(const ::perfetto::protos::TracePacket& packet) {
    auto& seq_state = sequence_state_[packet.trusted_packet_sequence_id()];
    if (packet.incremental_state_cleared()) seq_state = SequenceState{};

    if (!packet.has_track_event()) return;

    // Update incremental state.
    if (packet.has_interned_data()) {
      const auto& interned_data = packet.interned_data();
      for (const auto& it : interned_data.event_names()) {
        CHECK_EQ(seq_state.event_names_.find(it.iid()),
                 seq_state.event_names_.end());
        seq_state.event_names_[it.iid()] = it.name();
      }
    }
    const auto& track_event = packet.track_event();
    auto name = seq_state.event_names_[track_event.name_iid()];
    if (name != "Profile" && name != "ProfileChunk") return;

    CHECK_EQ(1, track_event.debug_annotations_size());
    CHECK(track_event.debug_annotations()[0].has_legacy_json_value());
    CHECK(!profile_id_ ||
          track_event.legacy_event().unscoped_id() == profile_id_);
    profile_id_ = track_event.legacy_event().unscoped_id();
    result_json_ += result_json_.empty() ? "[" : ",\n";
    result_json_ += track_event.debug_annotations()[0].legacy_json_value();
  }

  std::string result_json_;
  uint64_t profile_id_ = 0;

  struct SequenceState {
    std::map<uint64_t, std::string> event_names_;
  };
  std::map<uint32_t, SequenceState> sequence_state_;
};

#else

class CpuProfileEventChecker : public v8::platform::tracing::TraceWriter {
 public:
  void AppendTraceEvent(TraceObject* trace_event) override {
    if (trace_event->name() != std::string("Profile") &&
        trace_event->name() != std::string("ProfileChunk")) {
      return;
    }
    CHECK(!profile_id_ || trace_event->id() == profile_id_);
    CHECK_EQ(1, trace_event->num_args());
    CHECK_EQ(TRACE_VALUE_TYPE_CONVERTABLE, trace_event->arg_types()[0]);
    profile_id_ = trace_event->id();
    v8::ConvertableToTraceFormat* arg =
        trace_event->arg_convertables()[0].get();
    result_json_ += result_json_.empty() ? "[" : ",\n";
    arg->AppendAsTraceFormat(&result_json_);
  }
  void Flush() override { result_json_ += "]"; }

  const std::string& result_json() const { return result_json_; }
  void Reset() {
    result_json_.clear();
    profile_id_ = 0;
  }

 private:
  std::string result_json_;
  uint64_t profile_id_ = 0;
};

#endif  // !V8_USE_PERFETTO

TEST_F(CpuProfilerTest, TracingCpuProfiler) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  auto* tracing_controller =
      static_cast<v8::platform::tracing::TracingController*>(
          i::V8::GetCurrentPlatform()->GetTracingController());

#ifdef V8_USE_PERFETTO
  std::ostringstream perfetto_output;
  tracing_controller->InitializeForPerfetto(&perfetto_output);
  CpuProfilerListener listener;
  tracing_controller->SetTraceEventListenerForTesting(&listener);
#else
  CpuProfileEventChecker* event_checker = new CpuProfileEventChecker();
  TraceBuffer* ring_buffer =
      TraceBuffer::CreateTraceBufferRingBuffer(1, event_checker);
  tracing_controller->Initialize(ring_buffer);
#endif

  bool result = false;
  for (int run_duration = 50; !result; run_duration += 50) {
    TraceConfig* trace_config = new TraceConfig();
    trace_config->AddIncludedCategory(
        TRACE_DISABLED_BY_DEFAULT("v8.cpu_profiler"));

    std::string test_code = R"(
        function foo() {
          let s = 0;
          const endTime = Date.now() + )" +
                            std::to_string(run_duration) + R"(
          while (Date.now() < endTime) s += Math.cos(s);
          return s;
        }
        foo();)";

    tracing_controller->StartTracing(trace_config);
    CompileRun(test_code.c_str());
#ifdef V8_USE_PERFETTO
    TrackEvent::Flush();
#endif
    tracing_controller->StopTracing();

#ifdef V8_USE_PERFETTO
    std::string profile_json = listener.result_json();
    listener.Reset();
#else
    std::string profile_json = event_checker->result_json();
    event_checker->Reset();
#endif
    CHECK_LT(0u, profile_json.length());
    printf("Profile JSON: %s\n", profile_json.c_str());

    std::string profile_checker_code = R"(
        function checkProfile(json) {
          const profile_header = json[0];
          if (typeof profile_header['startTime'] !== 'number')
            return false;
          if (profile_header.source !== 'Internal')
            return false;
          if (!json.every(event => event.source === 'Internal'))
            return false;
          return json.some(event => (event.lines || []).some(line => line)) &&
              json.filter(e => e.cpuProfile && e.cpuProfile.nodes)
              .some(e => e.cpuProfile.nodes
                  .some(n => n.callFrame.codeType == "JS"));
        }
        checkProfile()" + profile_json +
                                       ")";
    result =
        CompileRunChecked(isolate(), profile_checker_code.c_str())->IsTrue();
  }

#ifndef V8_USE_PERFETTO
  static_cast<v8::platform::tracing::TracingController*>(
      i::V8::GetCurrentPlatform()->GetTracingController())
      ->Initialize(nullptr);
#endif  // !V8_USE_PERFETTO
}

TEST_F(CpuProfilerTest, CpuProfilingOptionsProfileSource) {
  {
    v8::CpuProfilingOptions options;
    CHECK_EQ(v8::CpuProfileSource::kUnspecified, options.profile_source());
  }

  {
    v8::CpuProfilingOptions options(
        v8::kLeafNodeLineNumbers, v8::CpuProfilingOptions::kNoSampleLimit, 0,
        v8::MaybeLocal<v8::Context>(), v8::CpuProfileSource::kInspector);
    CHECK_EQ(v8::CpuProfileSource::kInspector, options.profile_source());
  }

  {
    v8::CpuProfilingOptions options(
        v8::kLeafNodeLineNumbers, v8::CpuProfilingOptions::kNoSampleLimit, 0,
        v8::MaybeLocal<v8::Context>(), v8::CpuProfileSource::kSelfProfiling);
    CHECK_EQ(v8::CpuProfileSource::kSelfProfiling, options.profile_source());
  }

  {
    v8::CpuProfilingOptions options(
        v8::kLeafNodeLineNumbers, v8::CpuProfilingOptions::kNoSampleLimit, 0,
        v8::MaybeLocal<v8::Context>(), v8::CpuProfileSource::kInternal);
    CHECK_EQ(v8::CpuProfileSource::kInternal, options.profile_source());
  }
}

TEST_F(CpuProfilerTest, Issue763073) {
  class AllowNativesSyntax {
   public:
    AllowNativesSyntax()
        : allow_natives_syntax_(i::v8_flags.allow_natives_syntax),
          trace_deopt_(i::v8_flags.trace_deopt) {
      i::v8_flags.allow_natives_syntax.Set(true);
      i::v8_flags.trace_deopt.Set(true);
    }

    ~AllowNativesSyntax() {
      i::v8_flags.allow_natives_syntax.Set(allow_natives_syntax_);
      i::v8_flags.trace_deopt.Set(trace_deopt_);
    }

   private:
    bool allow_natives_syntax_;
    bool trace_deopt_;
  };

  AllowNativesSyntax allow_natives_syntax_scope;
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  CompileRun(
      "function f() { return function g(x) { }; }"
      // Create first closure, optimize it, and deoptimize it.
      "var g = f();"
      "%PrepareFunctionForOptimization(g);\n"
      "g(1);"
      "%OptimizeFunctionOnNextCall(g);"
      "g(1);"
      "%DeoptimizeFunction(g);"
      // Create second closure, and optimize it. This will create another
      // optimized code object and put in the (shared) type feedback vector.
      "var h = f();"
      "%PrepareFunctionForOptimization(h);\n"
      "h(1);"
      "%OptimizeFunctionOnNextCall(h);"
      "h(1);");

  // Start profiling.
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(env.isolate());
  v8::Local<v8::String> profile_name = v8_str("test");

  // Here we test that the heap iteration upon profiling start is not
  // confused by having a deoptimized code object for a closure while
  // having a different optimized code object in the type feedback vector.
  cpu_profiler->StartProfiling(profile_name);
  v8::CpuProfile* p = cpu_profiler->StopProfiling(profile_name);
  p->Delete();
  cpu_profiler->Dispose();
}

const char* js_collect_sample_api_source =
    "%NeverOptimizeFunction(start);\n"
    "function start() {\n"
    "  CollectSample();\n"
    "}";

TEST_F(CpuProfilerTest, StaticCollectSampleAPI) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());

  CompileRun(js_collect_sample_api_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 100);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = GetChild(env.local(), root, "start");
  GetChild(env.local(), start_node, "CollectSample");

  profile->Delete();
}

TEST_F(CpuProfilerTest, CodeEntriesMemoryLeak) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  std::string source = "function start() {}\n";
  for (int i = 0; i < 1000; ++i) {
    source += "function foo" + std::to_string(i) + "() { return " +
              std::to_string(i) +
              "; }\n"
              "foo" +
              std::to_string(i) + "();\n";
  }
  CompileRun(source.c_str());
  v8::Local<v8::Function> function = GetFunction(env, "start");

  ProfilerHelper helper(env);

  for (int j = 0; j < 100; ++j) {
    v8::CpuProfile* profile = helper.Run(function, nullptr, 0);
    profile->Delete();
  }

  i::CpuProfiler* profiler =
      reinterpret_cast<i::CpuProfiler*>(helper.profiler());
  CHECK(!profiler->profiler_listener_for_test());
}

TEST_F(CpuProfilerTest, NativeFrameStackTrace) {
  // A test for issue https://crbug.com/768540
  // When a sample lands in a native function which has not EXIT frame
  // stack frame iterator used to bail out and produce an empty stack trace.
  // The source code below makes v8 call the
  // v8::internal::StringTable::TryStringToIndexOrLookupExisting native function
  // without producing an EXIT frame.
  v8::HandleScope scope(isolate());
  v8::Local<v8::Context> env = NewProfilerContext();
  v8::Context::Scope context_scope(env);

  const char* source = R"(
      function jsFunction() {
        var s = {};
        for (var i = 0; i < 1e4; ++i) {
          for (var j = 0; j < 100; j++) {
            s['item' + j] = 'alph';
          }
        }
      })";

  CompileRun(source);
  v8::Local<v8::Function> function = GetFunction(env, "jsFunction");

  ProfilerHelper helper(env);

  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 100, 0);

  // Count the fraction of samples landing in 'jsFunction' (valid stack)
  // vs '(program)' (no stack captured).
  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* js_function = FindChild(root, "jsFunction");
  const v8::CpuProfileNode* program = FindChild(root, "(program)");
  if (program) {
    unsigned js_function_samples = TotalHitCount(js_function);
    unsigned program_samples = TotalHitCount(program);
    double valid_samples_ratio =
        1. * js_function_samples / (js_function_samples + program_samples);
    i::PrintF("Ratio: %f\n", valid_samples_ratio);
    // TODO(alph): Investigate other causes of dropped frames. The ratio
    // should be close to 99%.
    CHECK_GE(valid_samples_ratio, 0.3);
  }

  profile->Delete();
}

TEST_F(CpuProfilerTest, SourcePositionTable) {
  i::SourcePositionTable info;

  // Newly created tables should return NoLineNumberInfo for any lookup.
  int no_info = v8::CpuProfileNode::kNoLineNumberInfo;
  CHECK_EQ(no_info, info.GetSourceLineNumber(std::numeric_limits<int>::min()));
  CHECK_EQ(no_info, info.GetSourceLineNumber(0));
  CHECK_EQ(SourcePosition::kNotInlined, info.GetInliningId(0));
  CHECK_EQ(no_info, info.GetSourceLineNumber(1));
  CHECK_EQ(no_info, info.GetSourceLineNumber(9));
  CHECK_EQ(no_info, info.GetSourceLineNumber(10));
  CHECK_EQ(no_info, info.GetSourceLineNumber(11));
  CHECK_EQ(no_info, info.GetSourceLineNumber(19));
  CHECK_EQ(no_info, info.GetSourceLineNumber(20));
  CHECK_EQ(no_info, info.GetSourceLineNumber(21));
  CHECK_EQ(no_info, info.GetSourceLineNumber(100));
  CHECK_EQ(SourcePosition::kNotInlined, info.GetInliningId(100));
  CHECK_EQ(no_info, info.GetSourceLineNumber(std::numeric_limits<int>::max()));

  info.SetPosition(10, {1, 0}, SourcePosition::kNotInlined);
  info.SetPosition(20, {2, 0}, SourcePosition::kNotInlined);

  // The only valid return values are 1 or 2 - every pc maps to a line
  // number.
  CHECK_EQ(1, info.GetSourceLineNumber(std::numeric_limits<int>::min()));
  CHECK_EQ(1, info.GetSourceLineNumber(0));
  CHECK_EQ(1, info.GetSourceLineNumber(1));
  CHECK_EQ(1, info.GetSourceLineNumber(9));
  CHECK_EQ(1, info.GetSourceLineNumber(10));
  CHECK_EQ(1, info.GetSourceLineNumber(11));
  CHECK_EQ(1, info.GetSourceLineNumber(19));
  CHECK_EQ(1, info.GetSourceLineNumber(20));
  CHECK_EQ(2, info.GetSourceLineNumber(21));
  CHECK_EQ(2, info.GetSourceLineNumber(100));
  CHECK_EQ(2, info.GetSourceLineNumber(std::numeric_limits<int>::max()));

  CHECK_EQ(SourcePosition::kNotInlined, info.GetInliningId(0));
  CHECK_EQ(SourcePosition::kNotInlined, info.GetInliningId(100));

  // Test SetPosition behavior.
  info.SetPosition(25, {3, 0}, 0);
  CHECK_EQ(2, info.GetSourceLineNumber(21));
  CHECK_EQ(3, info.GetSourceLineNumber(100));
  CHECK_EQ(3, info.GetSourceLineNumber(std::numeric_limits<int>::max()));

  CHECK_EQ(SourcePosition::kNotInlined, info.GetInliningId(21));
  CHECK_EQ(0, info.GetInliningId(100));

  // Test that subsequent SetPosition calls with the same pc_offset are ignored.
  info.SetPosition(25,
                   {
                       4,
                       0,
                   },
                   SourcePosition::kNotInlined);
  CHECK_EQ(2, info.GetSourceLineNumber(21));
  CHECK_EQ(3, info.GetSourceLineNumber(100));
  CHECK_EQ(3, info.GetSourceLineNumber(std::numeric_limits<int>::max()));

  CHECK_EQ(SourcePosition::kNotInlined, info.GetInliningId(21));
  CHECK_EQ(0, info.GetInliningId(100));
}

TEST_F(CpuProfilerTest, MultipleProfilers) {
  std::unique_ptr<CpuProfiler> profiler1(new CpuProfiler(i_isolate()));
  std::unique_ptr<CpuProfiler> profiler2(new CpuProfiler(i_isolate()));
  profiler1->StartProfiling("1");
  profiler2->StartProfiling("2");
  profiler1->StopProfiling("1");
  profiler2->StopProfiling("2");
}

// Tests that logged CodeCreateEvent calls do not crash a reused CpuProfiler.
// crbug.com/929928
TEST_F(CpuProfilerTest, CrashReusedProfiler) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  std::unique_ptr<CpuProfiler> profiler(new CpuProfiler(isolate));
  profiler->StartProfiling("1");
  profiler->StopProfiling("1");

  profiler->StartProfiling("2");
  CreateCode(isolate, &env);
  profiler->StopProfiling("2");
}

// Tests that samples from different profilers on the same isolate do not leak
// samples to each other. See crbug.com/v8/8835.
TEST_F(CpuProfilerTest, MultipleProfilersSampleIndependently) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  // Create two profilers- one slow ticking one, and one fast ticking one.
  // Ensure that the slow ticking profiler does not receive samples from the
  // fast ticking one.
  std::unique_ptr<CpuProfiler> slow_profiler(new CpuProfiler(i_isolate()));
  slow_profiler->set_sampling_interval(base::TimeDelta::FromSeconds(1));
  slow_profiler->StartProfiling("1", {kLeafNodeLineNumbers});

  CompileRun(R"(
    function start() {
      let val = 1;
      for (let i = 0; i < 10e3; i++) {
        val = (val * 2) % 3;
      }
      return val;
    }
  )");
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");
  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0, 100, 0);

  auto slow_profile = slow_profiler->StopProfiling("1");
  CHECK_GT(profile->GetSamplesCount(), slow_profile->samples_count());
}

void ProfileSomeCode(v8::Isolate* isolate) {
  v8::Isolate::Scope isolate_scope(isolate);
  v8::HandleScope scope(isolate);
  LocalContext context(isolate);

  v8::CpuProfiler* profiler = v8::CpuProfiler::New(isolate);

  v8::Local<v8::String> profile_name = v8_str("1");
  profiler->StartProfiling(profile_name);
  const char* source = R"(
      function foo() {
        var x = 0;
        for (var i = 0; i < 1e3; i++) {
          for (var j = 0; j < 1e3; j++) {
            x = i * j;
          }
        }
        return x;
      }
      foo();
    )";

  CompileRun(source);
  profiler->StopProfiling(profile_name);
  profiler->Dispose();
}

class IsolateThread : public v8::internal::SandboxableThread {
 public:
  IsolateThread() : SandboxableThread(Options("IsolateThread")) {}

  void Run() override {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    ProfileSomeCode(isolate);
    isolate->Dispose();
  }
};

// Checking for crashes and TSAN issues with multiple isolates profiling.
TEST_F(CpuProfilerUninitializedTest, MultipleIsolates) {
  IsolateThread thread1;
  IsolateThread thread2;

  CHECK(thread1.Start());
  CHECK(thread2.Start());

  thread1.Join();
  thread2.Join();
}

// Varying called function frame sizes increases the chance of something going
// wrong if sampling an unlocked frame. We also prevent optimization to prevent
// inlining so each function call has its own frame.
const char* varying_frame_size_script = R"(
    %NeverOptimizeFunction(maybeYield0);
    %NeverOptimizeFunction(maybeYield1);
    %NeverOptimizeFunction(maybeYield2);
    %NeverOptimizeFunction(bar);
    %NeverOptimizeFunction(foo);
    function maybeYield0(n) {
      YieldIsolate(Math.random() > yieldLimit);
    }
    function maybeYield1(n) {
      YieldIsolate(Math.random() > yieldLimit);
    }
    function maybeYield2(n) {
      YieldIsolate(Math.random() > yieldLimit);
    }
    maybeYield = [maybeYield0 ,maybeYield1, maybeYield2];
    function bar(threadNumber, a, b, c, d) {
      maybeYield[threadNumber](Math.random());
      return a.length + b.length + c.length + d.length;
    }
    function foo(timeLimit, yieldProbability, threadNumber) {
      yieldLimit = 1 - yieldProbability;
      const startTime = Date.now();
      for (let i = 0; i < 1e6; i++) {
        maybeYield[threadNumber](1);
        bar(threadNumber, "Hickory", "Dickory", "Doc", "Mouse");
        YieldIsolate(Math.random() > 0.999);
        if ((Date.now() - startTime) > timeLimit) break;
      }
    }
  )";

class UnlockingThread : public v8::internal::SandboxableThread {
 public:
  UnlockingThread(v8::Isolate* isolate, v8::Local<v8::Context> env,
                  int32_t threadNumber)
      : SandboxableThread(Options("UnlockingThread")),
        isolate_(isolate),
        env_(isolate, env),
        threadNumber_(threadNumber) {}

  void Run() override {
    v8::Locker locker(isolate_);
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> env = v8::Local<v8::Context>::New(isolate_, env_);
    Profile(isolate_, env, threadNumber_);
  }

  static void Profile(v8::Isolate* isolate, v8::Local<v8::Context> env,
                      int32_t threadNumber) {
    CHECK_LT(threadNumber, maxThreads_);
    v8::Context::Scope context_scope(env);
    v8::CpuProfiler* profiler = v8::CpuProfiler::New(isolate);
    profiler->SetSamplingInterval(200);
    v8::Local<v8::String> profile_name = v8_str("1");
    profiler->StartProfiling(profile_name);
    int32_t time_limit = 200;
    double yield_probability = 0.001;
    v8::Local<v8::Value> args[] = {v8::Integer::New(isolate, time_limit),
                                   v8::Number::New(isolate, yield_probability),
                                   v8::Integer::New(isolate, threadNumber)};
    v8::Local<v8::Function> function = GetFunction(env, "foo");
    function->Call(env, env->Global(), arraysize(args), args).ToLocalChecked();
    const v8::CpuProfile* profile = profiler->StopProfiling(profile_name);
    const CpuProfileNode* root = profile->GetTopDownRoot();
    for (int32_t number = 0; number < maxThreads_; number++) {
      std::string maybeYield = "maybeYield" + std::to_string(number);
      unsigned hit_count = TotalHitCount(root, maybeYield);
      if (hit_count) CHECK_EQ(number, threadNumber);
    }
    profiler->Dispose();
  }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Context> env_;
  int32_t threadNumber_;
  static const int32_t maxThreads_ = 3;
};

// Checking for crashes with multiple thread/single Isolate profiling.
TEST_F(CpuProfilerUninitializedTest, MultipleThreadsSingleIsolate) {
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> env = NewProfilerContext(isolate);
    v8::Context::Scope context_scope(env);
    AddGlobalFunction(
        env, "YieldIsolate",
        [](const v8::FunctionCallbackInfo<v8::Value>& info) {
          v8::Isolate* isolate = info.GetIsolate();
          if (!info[0]->IsTrue()) return;
          isolate->Exit();
          {
            v8::Unlocker unlocker(isolate);
            v8::base::OS::Sleep(v8::base::TimeDelta::FromMilliseconds(1));
          }
          isolate->Enter();
        });

    CompileRun(varying_frame_size_script);
    UnlockingThread thread1(isolate, env, 1);
    UnlockingThread thread2(isolate, env, 2);

    CHECK(thread1.Start());
    CHECK(thread2.Start());

    // For good measure, profile on our own thread
    UnlockingThread::Profile(isolate, env, 0);
    isolate->Exit();
    {
      v8::Unlocker unlocker(isolate);
      thread1.Join();
      thread2.Join();
    }
    isolate->Enter();
    EmptyMessageQueues(isolate);
  }
  isolate->Dispose();
}

// Tests that StopProfiling doesn't wait for the next sample tick in order to
// stop, but rather exits early before a given wait threshold.
TEST_F(CpuProfilerTest, FastStopProfiling) {
  static const base::TimeDelta kLongInterval = base::TimeDelta::FromSeconds(10);
  static const base::TimeDelta kWaitThreshold = base::TimeDelta::FromSeconds(5);

  std::unique_ptr<CpuProfiler> profiler(new CpuProfiler(i_isolate()));
  profiler->set_sampling_interval(kLongInterval);
  profiler->StartProfiling("", {kLeafNodeLineNumbers});

  v8::Platform* platform = v8::internal::V8::GetCurrentPlatform();
  int64_t start = platform->CurrentClockTimeMilliseconds();
  profiler->StopProfiling("");
  int64_t duration = platform->CurrentClockTimeMilliseconds() - start;

  CHECK_LT(duration, kWaitThreshold.InMilliseconds());
}

// Tests that when current_profiles->size() is greater than the max allowable
// number of concurrent profiles (100), we don't allow a new Profile to be
// profiled
TEST_F(CpuProfilerTest, MaxSimultaneousProfiles) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  v8::CpuProfiler* profiler = v8::CpuProfiler::New(env.isolate());

  // Spin up first profiler. Verify that status is kStarted
  CpuProfilingStatus firstStatus = profiler->StartProfiling(
      v8_str("1us"), {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                      v8::CpuProfilingOptions::kNoSampleLimit, 1});

  CHECK_EQ(firstStatus, CpuProfilingStatus::kStarted);

  // Spin up profiler with same title. Verify that status is kAlreadyStarted
  CpuProfilingStatus startedStatus = profiler->StartProfiling(
      v8_str("1us"), {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                      v8::CpuProfilingOptions::kNoSampleLimit, 1});

  CHECK_EQ(startedStatus, CpuProfilingStatus::kAlreadyStarted);

  // Spin up 99 more profilers, maxing out CpuProfilersCollection.
  // Check they all return status of kStarted
  for (int i = 2; i <= CpuProfilesCollection::kMaxSimultaneousProfiles; i++) {
    CpuProfilingStatus status =
        profiler->StartProfiling(v8_str((std::to_string(i) + "us").c_str()),
                                 {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                  v8::CpuProfilingOptions::kNoSampleLimit, i});
    CHECK_EQ(status, CpuProfilingStatus::kStarted);
  }

  // Spin up 101st profiler. Verify status is kErrorTooManyProfilers
  CpuProfilingStatus errorStatus = profiler->StartProfiling(
      v8_str("101us"), {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                        v8::CpuProfilingOptions::kNoSampleLimit, 2});

  CHECK_EQ(errorStatus, CpuProfilingStatus::kErrorTooManyProfilers);

  // Clean up, otherwise will show a crash.
  for (int i = 1; i <= CpuProfilesCollection::kMaxSimultaneousProfiles + 1;
       i++) {
    profiler->StopProfiling(v8_str((std::to_string(i) + "us").c_str()));
  }
}

TEST_F(CpuProfilerTest, LowPrecisionSamplingStartStopInternal) {
  i::Isolate* isolate = i_isolate();
  CodeEntryStorage storage;
  CpuProfilesCollection profiles(isolate);
  ProfilerCodeObserver code_observer(isolate, storage);
  Symbolizer symbolizer(code_observer.instruction_stream_map());
  std::unique_ptr<ProfilerEventsProcessor> processor(
      new SamplingEventsProcessor(
          isolate, &symbolizer, &code_observer, &profiles,
          v8::base::TimeDelta::FromMicroseconds(100), false,
          /* sample_context_extractor */ nullptr));
  CHECK(processor->Start());
  processor->StopSynchronously();
}

TEST_F(CpuProfilerTest, LowPrecisionSamplingStartStopPublic) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(env.isolate());
  cpu_profiler->SetUsePreciseSampling(false);
  v8::Local<v8::String> profile_name = v8_str("");
  cpu_profiler->StartProfiling(profile_name, true);
  cpu_profiler->StopProfiling(profile_name);
  cpu_profiler->Dispose();
}

const char* naming_test_source = R"(
  (function testAssignmentPropertyNamedFunction() {
    let object = {};
    object.propNamed = function () {
      CollectSample();
    };
    object.propNamed();
  })();
  )";

TEST_F(CpuProfilerTest, StandardNaming) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  InstallCollectSampleFunction(env.local());

  v8::CpuProfiler* profiler =
      v8::CpuProfiler::New(env.isolate(), kStandardNaming);

  const auto profile_name = v8_str("");
  profiler->StartProfiling(profile_name);
  CompileRun(naming_test_source);
  auto* profile = profiler->StopProfiling(profile_name);

  auto* root = profile->GetTopDownRoot();
  auto* toplevel = FindChild(root, "");
  DCHECK(toplevel);

  auto* prop_assignment_named_test =
      GetChild(env.local(), toplevel, "testAssignmentPropertyNamedFunction");
  CHECK(FindChild(prop_assignment_named_test, ""));

  profiler->Dispose();
}

TEST_F(CpuProfilerTest, DebugNaming) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  InstallCollectSampleFunction(env.local());

  v8::CpuProfiler* profiler = v8::CpuProfiler::New(env.isolate(), kDebugNaming);

  const auto profile_name = v8_str("");
  profiler->StartProfiling(profile_name);
  CompileRun(naming_test_source);
  auto* profile = profiler->StopProfiling(profile_name);

  auto* root = profile->GetTopDownRoot();
  auto* toplevel = FindChild(root, "");
  DCHECK(toplevel);

  auto* prop_assignment_named_test =
      GetChild(env.local(), toplevel, "testAssignmentPropertyNamedFunction");
  CHECK(FindChild(prop_assignment_named_test, "object.propNamed"));

  profiler->Dispose();
}

TEST_F(CpuProfilerTest, SampleLimit) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  CompileRun(R"(
    function start() {
      let val = 1;
      for (let i = 0; i < 10e3; i++) {
        val = (val * 2) % 3;
      }
      return val;
    }
  )");

  // Take 100 samples of `start`, but set the max samples to 50.
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");
  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile =
      helper.Run(function, nullptr, 0, 100, 0,
                 v8::CpuProfilingMode::kLeafNodeLineNumbers, 50);

  CHECK_EQ(profile->GetSamplesCount(), 50);
}

// Tests that a CpuProfile instance subsamples from a stream of tick samples
// appropriately.
TEST_F(CpuProfilerTest, ProflilerSubsampling) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer->instruction_stream_map());
  ProfilerEventsProcessor* processor = new SamplingEventsProcessor(
      isolate, symbolizer, code_observer, profiles,
      v8::base::TimeDelta::FromMicroseconds(1),
      /* use_precise_sampling */ true, /* sample_context_extractor */ nullptr);
  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging, profiles,
                       symbolizer, processor, code_observer);

  // Create a new CpuProfile that wants samples at 8us.
  CpuProfile profile(&profiler, 1, "",
                     {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                      v8::CpuProfilingOptions::kNoSampleLimit, 8});
  // Verify that the first sample is always included.
  CHECK(profile.CheckSubsample(base::TimeDelta::FromMicroseconds(10)));

  // 4 2us samples should result in one 8us sample.
  CHECK(!profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));
  CHECK(!profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));
  CHECK(!profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));
  CHECK(profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));

  // Profiles should expect the source sample interval to change, in which case
  // they should still take the first sample elapsed after their interval.
  CHECK(!profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));
  CHECK(!profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));
  CHECK(!profile.CheckSubsample(base::TimeDelta::FromMicroseconds(2)));
  CHECK(profile.CheckSubsample(base::TimeDelta::FromMicroseconds(4)));

  // Aligned samples (at 8us) are always included.
  CHECK(profile.CheckSubsample(base::TimeDelta::FromMicroseconds(8)));

  // Samples with a rate of 0 should always be included.
  CHECK(profile.CheckSubsample(base::TimeDelta::FromMicroseconds(0)));
}

// Tests that the base sampling rate of a CpuProfilesCollection is dynamically
// chosen based on the GCD of its child profiles.
TEST_F(CpuProfilerTest, DynamicResampling) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer->instruction_stream_map());
  ProfilerEventsProcessor* processor = new SamplingEventsProcessor(
      isolate, symbolizer, code_observer, profiles,
      v8::base::TimeDelta::FromMicroseconds(1),
      /* use_precise_sampling */ true, /* sample_context_extractor */ nullptr);
  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging, profiles,
                       symbolizer, processor, code_observer);

  // Set a 1us base sampling rate, dividing all possible intervals.
  profiler.set_sampling_interval(base::TimeDelta::FromMicroseconds(1));

  // Verify that the sampling interval with no started profilers is unset.
  CHECK_EQ(profiles->GetCommonSamplingInterval(), base::TimeDelta());

  // Add a 10us profiler, verify that the base sampling interval is as high as
  // possible (10us).
  ProfilerId id_10us =
      profiles
          ->StartProfiling("10us",
                           {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                            v8::CpuProfilingOptions::kNoSampleLimit, 10})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(10));

  // Add a 5us profiler, verify that the base sampling interval is as high as
  // possible given a 10us and 5us profiler (5us).
  ProfilerId id_5us =
      profiles
          ->StartProfiling("5us", {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                   v8::CpuProfilingOptions::kNoSampleLimit, 5})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(5));

  // Add a 3us profiler, verify that the base sampling interval is 1us (due to
  // coprime intervals).
  ProfilerId id_3us =
      profiles
          ->StartProfiling("3us", {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                   v8::CpuProfilingOptions::kNoSampleLimit, 3})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(1));

  // Remove the 5us profiler, verify that the sample interval stays at 1us.
  profiles->StopProfiling(id_5us);
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(1));

  // Remove the 10us profiler, verify that the sample interval becomes 3us.
  profiles->StopProfiling(id_10us);
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(3));

  // Remove the 3us profiler, verify that the sample interval becomes unset.
  profiles->StopProfiling(id_3us);
  CHECK_EQ(profiles->GetCommonSamplingInterval(), base::TimeDelta());
}

// Ensures that when a non-unit base sampling interval is set on the profiler,
// that the sampling rate gets snapped to the nearest multiple prior to GCD
// computation.
TEST_F(CpuProfilerTest, DynamicResamplingWithBaseInterval) {
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);
  Symbolizer* symbolizer =
      new Symbolizer(code_observer->instruction_stream_map());
  ProfilerEventsProcessor* processor = new SamplingEventsProcessor(
      isolate, symbolizer, code_observer, profiles,
      v8::base::TimeDelta::FromMicroseconds(1),
      /* use_precise_sampling */ true, /* sample_context_extractor */ nullptr);
  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging, profiles,
                       symbolizer, processor, code_observer);

  profiler.set_sampling_interval(base::TimeDelta::FromMicroseconds(7));

  // Verify that the sampling interval with no started profilers is unset.
  CHECK_EQ(profiles->GetCommonSamplingInterval(), base::TimeDelta());

  // Add a profiler with an unset sampling interval, verify that the common
  // sampling interval is equal to the base.
  ProfilerId unset_id =
      profiles
          ->StartProfiling("unset", {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                     v8::CpuProfilingOptions::kNoSampleLimit})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(7));
  profiles->StopProfiling(unset_id);

  // Adding a 8us sampling interval rounds to a 14us base interval.
  ProfilerId id_8us =
      profiles
          ->StartProfiling("8us", {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                   v8::CpuProfilingOptions::kNoSampleLimit, 8})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(14));

  // Adding a 4us sampling interval should cause a lowering to a 7us interval.
  ProfilerId id_4us =
      profiles
          ->StartProfiling("4us", {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                   v8::CpuProfilingOptions::kNoSampleLimit, 4})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(7));

  // Removing the 4us sampling interval should restore the 14us sampling
  // interval.
  profiles->StopProfiling(id_4us);
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(14));

  // Removing the 8us sampling interval should unset the common sampling
  // interval.
  profiles->StopProfiling(id_8us);
  CHECK_EQ(profiles->GetCommonSamplingInterval(), base::TimeDelta());

  // A sampling interval of 0us should enforce all profiles to have a sampling
  // interval of 0us (the only multiple of 0).
  profiler.set_sampling_interval(base::TimeDelta::FromMicroseconds(0));
  ProfilerId id_5us =
      profiles
          ->StartProfiling("5us", {v8::CpuProfilingMode::kLeafNodeLineNumbers,
                                   v8::CpuProfilingOptions::kNoSampleLimit, 5})
          .id;
  CHECK_EQ(profiles->GetCommonSamplingInterval(),
           base::TimeDelta::FromMicroseconds(0));
  profiles->StopProfiling(id_5us);
}

// Tests that functions compiled after a started profiler is stopped are still
// visible when the profiler is started again. (https://crbug.com/v8/9151)
TEST_F(CpuProfilerTest, Bug9151StaleCodeEntries) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());

  v8::CpuProfiler* profiler =
      v8::CpuProfiler::New(env.isolate(), kDebugNaming, kEagerLogging);
  v8::Local<v8::String> profile_name = v8_str("");

  // Warm up the profiler to create the initial code map.
  profiler->StartProfiling(profile_name);
  profiler->StopProfiling(profile_name);

  // Log a function compilation (executed once to force a compilation).
  CompileRun(R"(
      function start() {
        CollectSample();
      }
      start();
  )");

  // Restart the profiler, and execute both the JS function and callback.
  profiler->StartProfiling(profile_name, true);
  CompileRun("start();");
  v8::CpuProfile* profile = profiler->StopProfiling(profile_name);

  auto* root = profile->GetTopDownRoot();
  auto* toplevel = GetChild(env.local(), root, "");

  auto* start = FindChild(env.local(), toplevel, "start");
  CHECK(start);

  auto* callback = FindChild(env.local(), start, "CollectSample");
  CHECK(callback);
}

// Tests that functions from other contexts aren't recorded when filtering for
// another context.
TEST_F(CpuProfilerTest, ContextIsolation) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext execution_env;
  i::HandleScope scope(execution_env.i_isolate());

  // Install CollectSample callback for more deterministic sampling.
  InstallCollectSampleFunction(execution_env.local());

  ProfilerHelper helper(execution_env.local());
  CompileRun(R"(
    function optimized() {
      CollectSample();
    }

    function unoptimized() {
      CollectSample();
    }

    function start() {
      // Test optimized functions
      %PrepareFunctionForOptimization(optimized);
      optimized();
      optimized();
      %OptimizeFunctionOnNextCall(optimized);
      optimized();

      // Test unoptimized functions
      %NeverOptimizeFunction(unoptimized);
      unoptimized();

      // Test callback
      CollectSample();
    }
  )");
  v8::Local<v8::Function> function =
      GetFunction(execution_env.local(), "start");

  v8::CpuProfile* same_context_profile = helper.Run(
      function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
      v8::CpuProfilingOptions::kNoSampleLimit, execution_env.local());
  const v8::CpuProfileNode* root = same_context_profile->GetTopDownRoot();
  const v8::CpuProfileNode* start_node = FindChild(root, "start");
  CHECK(start_node);
  const v8::CpuProfileNode* optimized_node = FindChild(start_node, "optimized");
  CHECK(optimized_node);
  const v8::CpuProfileNode* unoptimized_node =
      FindChild(start_node, "unoptimized");
  CHECK(unoptimized_node);
  const v8::CpuProfileNode* callback_node =
      FindChild(start_node, "CollectSample");
  CHECK(callback_node);

  {
    LocalContext filter_env;
    v8::CpuProfile* diff_context_profile = helper.Run(
        function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
        v8::CpuProfilingOptions::kNoSampleLimit, filter_env.local());
    const v8::CpuProfileNode* diff_root =
        diff_context_profile->GetTopDownRoot();
    // Ensure that no children were recorded (including callbacks, builtins).
    CHECK(!FindChild(diff_root, "start"));

    CHECK_GT(diff_context_profile->GetSamplesCount(), 0);
    for (int i = 0; i < diff_context_profile->GetSamplesCount(); i++) {
      CHECK(diff_context_profile->GetSampleState(i) == StateTag::IDLE ||
            // GC State do not have a context
            diff_context_profile->GetSampleState(i) == StateTag::GC ||
            // first frame and native code reports as external
            diff_context_profile->GetSampleState(i) == StateTag::EXTERNAL);
    }
  }
}

void ValidateEmbedderState(v8::CpuProfile* profile,
                           EmbedderStateTag expected_tag) {
  for (int i = 0; i < profile->GetSamplesCount(); i++) {
    if (profile->GetSampleState(i) == StateTag::GC ||
        profile->GetSampleState(i) == StateTag::LOGGING) {
      // Samples captured during a GC (including logging during GC) might not
      // have an EmbedderState
      CHECK(profile->GetSampleEmbedderState(i) == expected_tag ||
            profile->GetSampleEmbedderState(i) == EmbedderStateTag::EMPTY);
    } else {
      CHECK_EQ(profile->GetSampleEmbedderState(i), expected_tag);
    }
  }
}

// Tests that embedder states from other contexts aren't recorded
TEST_F(CpuProfilerTest, EmbedderContextIsolation) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext execution_env;
  i::HandleScope handle_scope(execution_env.i_isolate());

  v8::Isolate* isolate = execution_env.isolate();

  // Install CollectSample callback for more deterministic sampling.
  InstallCollectSampleFunction(execution_env.local());

  v8::Local<v8::Context> diff_context = v8::Context::New(isolate);
  {
    CHECK_NULL(i_isolate()->current_embedder_state());
    // prepare other embedder state
    EmbedderStateScope scope(isolate, diff_context, EmbedderStateTag::OTHER);
    CHECK_EQ(i_isolate()->current_embedder_state()->GetState(),
             EmbedderStateTag::OTHER);

    ProfilerHelper helper(execution_env.local());
    CompileRun(R"(
      function optimized() {
        CollectSample();
      }

      function unoptimized() {
        CollectSample();
      }

      function start() {
        // Test optimized functions
        %PrepareFunctionForOptimization(optimized);
        optimized();
        optimized();
        %OptimizeFunctionOnNextCall(optimized);
        optimized();

        // Test unoptimized functions
        %NeverOptimizeFunction(unoptimized);
        unoptimized();

        // Test callback
        CollectSample();
      }
    )");
    v8::Local<v8::Function> function =
        GetFunction(execution_env.local(), "start");

    v8::CpuProfile* profile = helper.Run(
        function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
        v8::CpuProfilingOptions::kNoSampleLimit, execution_env.local());
    ValidateEmbedderState(profile, EmbedderStateTag::EMPTY);
  }
  CHECK_NULL(i_isolate()->current_embedder_state());
}

// Tests that embedder states from same context are recorded
TEST_F(CpuProfilerTest, EmbedderStatePropagate) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext execution_env;
  i::HandleScope scope(execution_env.i_isolate());

  v8::Isolate* isolate = execution_env.isolate();

  // Install CollectSample callback for more deterministic sampling.
  InstallCollectSampleFunction(execution_env.local());

  {
    // prepare embedder state
    EmbedderState embedderState(isolate, execution_env.local(),
                                EmbedderStateTag::OTHER);
    CHECK_EQ(i_isolate()->current_embedder_state(), &embedderState);

    ProfilerHelper helper(execution_env.local());
    CompileRun(R"(
      function optimized() {
        CollectSample();
      }

      function unoptimized() {
        CollectSample();
      }

      function start() {
        // Test optimized functions
        %PrepareFunctionForOptimization(optimized);
        optimized();
        optimized();
        %OptimizeFunctionOnNextCall(optimized);
        optimized();

        // Test unoptimized functions
        %NeverOptimizeFunction(unoptimized);
        unoptimized();

        // Test callback
        CollectSample();
      }
    )");
    v8::Local<v8::Function> function =
        GetFunction(execution_env.local(), "start");

    v8::CpuProfile* profile = helper.Run(
        function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
        v8::CpuProfilingOptions::kNoSampleLimit, execution_env.local());
    ValidateEmbedderState(profile, EmbedderStateTag::OTHER);
  }
  CHECK_NULL(i_isolate()->current_embedder_state());
}

// Tests that embedder states from same context are recorded
// even after native context move
TEST_F(CpuProfilerTest, EmbedderStatePropagateNativeContextMove) {
  // Reusing context addresses will cause this test to fail.
  if (i::v8_flags.gc_global || i::v8_flags.stress_compaction ||
      i::v8_flags.stress_incremental_marking) {
    return;
  }
  // If no compaction is performed when a GC with stack is invoked (which
  // happens, e.g., with conservative stack scanning), this test will fail.
  if (!i::v8_flags.compact_with_stack) return;
  if (i::v8_flags.conservative_stack_scanning) return;
  if (i::v8_flags.precise_object_pinning) return;

  i::v8_flags.allow_natives_syntax.Set(true);
  ManualGCScope manual_gc_scope(i_isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  i::HandleScope scope(i_isolate());

  // Ensures that the context isn't allocated on a NEVER_EVACUATE page.
  AbandonCurrentlyFreeMemory(i_isolate()->heap()->old_space());

  LocalContext execution_env;
  v8::Isolate* isolate = execution_env.isolate();

  // Install CollectSample callback for more deterministic sampling.
  InstallCollectSampleFunction(execution_env.local());

  {
    // prepare embedder state
    EmbedderState embedderState(isolate, execution_env.local(),
                                EmbedderStateTag::OTHER);
    CHECK_EQ(i_isolate()->current_embedder_state(), &embedderState);

    i::Address initial_address =
        i_isolate()->current_embedder_state()->native_context_address();
    CHECK(!NormalPage::FromAddress(initial_address)->never_evacuate());

    // Install a function that triggers the native context to be moved.
    v8::Local<v8::FunctionTemplate> move_func_template =
        v8::FunctionTemplate::New(
            execution_env.isolate(),
            [](const v8::FunctionCallbackInfo<v8::Value>& info) {
              i::Isolate* isolate =
                  reinterpret_cast<i::Isolate*>(info.GetIsolate());
              i::ForceEvacuationCandidate(
                  i::NormalPage::FromHeapObject(isolate->raw_native_context()));
              i::InvokeMajorGC(isolate);
            });
    v8::Local<v8::Function> move_func =
        move_func_template->GetFunction(execution_env.local()).ToLocalChecked();
    move_func->SetName(v8_str("ForceNativeContextMove"));
    execution_env->Global()
        ->Set(execution_env.local(), v8_str("ForceNativeContextMove"),
              move_func)
        .FromJust();

    ProfilerHelper helper(execution_env.local());
    CompileRun(R"(
      function start() {
        ForceNativeContextMove();
        CollectSample();
      }
    )");
    v8::Local<v8::Function> function =
        GetFunction(execution_env.local(), "start");

    v8::CpuProfile* profile = helper.Run(
        function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
        v8::CpuProfilingOptions::kNoSampleLimit, execution_env.local());
    ValidateEmbedderState(profile, EmbedderStateTag::OTHER);

    i::Address new_address =
        i_isolate()->current_embedder_state()->native_context_address();
    CHECK_NE(initial_address, new_address);
  }
  CHECK_NULL(i_isolate()->current_embedder_state());
}

// Sentinel value returned by the test extractor. Must be a non-null,
// non-trivial bit pattern so we can distinguish "extractor ran and stored
// its value" from "context never set" (nullptr) and from accidental write
// of zero/one. The extractor counter records how many times the extractor
// was invoked, for sanity-checking.
void* const kSampleContextSentinel =
    reinterpret_cast<void*>(static_cast<uintptr_t>(0xCAFE'F00DULL));

std::atomic<int> g_extractor_call_count{0};

void* TestSampleContextExtractor(v8::Isolate*) {
  g_extractor_call_count.fetch_add(1, std::memory_order_relaxed);
  return kSampleContextSentinel;
}

// Samples are requested explicitly rather than waiting for the sampling
// thread, so that the expectations below hold regardless of how slowly the
// build under test executes.
constexpr int kCollectSampleCount = 10;

const char* sample_context_extractor_test_source =
    "function start() {\n"
    "  for (var i = 0; i < 10; i++) {\n"
    "    CollectSample();\n"
    "  }\n"
    "}\n";

// Tests that an embedder SampleContextExtractor installed via
// CpuProfiler::SetSampleContextExtractor is invoked for each sample and its
// return value is retrievable through CpuProfile::GetSampleContext.
TEST_F(CpuProfilerTest, SampleContextExtractor) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  g_extractor_call_count.store(0, std::memory_order_relaxed);

  InstallCollectSampleFunction(env.local());
  CompileRun(sample_context_extractor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(
      function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
      v8::CpuProfilingOptions::kNoSampleLimit, v8::Local<v8::Context>(),
      &TestSampleContextExtractor);

  // Every explicitly collected sample is recorded, plus the stack captured
  // when profiling started, plus however many the sampling thread managed.
  CHECK_GE(profile->GetSamplesCount(), kCollectSampleCount);

  // Every sample carries the value the extractor returned, whichever path
  // captured it. Any other value would mean V8 mangled the pointer in
  // transit.
  for (int i = 0; i < profile->GetSamplesCount(); ++i) {
    CHECK_EQ(kSampleContextSentinel, profile->GetSampleContext(i));
  }

  // The extractor runs once per captured sample, including any that were
  // dropped before reaching the profile.
  CHECK_GE(g_extractor_call_count.load(std::memory_order_relaxed),
           profile->GetSamplesCount());

  profile->Delete();
}

// Tests that when no extractor is installed on the CpuProfiler, every
// sample's GetSampleContext() returns nullptr (i.e. the default carries
// through, no spurious writes).
TEST_F(CpuProfilerTest, SampleContextExtractorAbsent) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(sample_context_extractor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  // helper.Run() installs no extractor by default.
  v8::CpuProfile* profile = helper.Run(function, nullptr, 0);

  CHECK_GE(profile->GetSamplesCount(), kCollectSampleCount);
  for (int i = 0; i < profile->GetSamplesCount(); ++i) {
    CHECK_NULL(profile->GetSampleContext(i));
  }
  profile->Delete();
}

// Tests that two CpuProfiler instances on the same isolate keep their
// extractors isolated from one another: each only sees the value its own
// extractor returned.
void* const kExtractorASentinel =
    reinterpret_cast<void*>(static_cast<uintptr_t>(0xAAAA'AAAAULL));
void* const kExtractorBSentinel =
    reinterpret_cast<void*>(static_cast<uintptr_t>(0xBBBB'BBBBULL));

void* ExtractorA(v8::Isolate*) { return kExtractorASentinel; }
void* ExtractorB(v8::Isolate*) { return kExtractorBSentinel; }

TEST_F(CpuProfilerTest, SampleContextExtractorPerProfilerIsolation) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(sample_context_extractor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  v8::CpuProfiler* profiler_a = v8::CpuProfiler::New(env.isolate());
  v8::CpuProfiler* profiler_b = v8::CpuProfiler::New(env.isolate());
  profiler_a->SetSampleContextExtractor(&ExtractorA);
  profiler_b->SetSampleContextExtractor(&ExtractorB);

  v8::Local<v8::String> name_a = v8_str("profile_a");
  v8::Local<v8::String> name_b = v8_str("profile_b");
  v8::CpuProfilingResult result_a =
      profiler_a->Start(name_a, /* record_samples */ true);
  v8::CpuProfilingResult result_b =
      profiler_b->Start(name_b, /* record_samples */ true);
  CHECK(result_a.status == v8::CpuProfilingStatus::kStarted);
  CHECK(result_b.status == v8::CpuProfilingStatus::kStarted);

  // CpuProfiler::CollectSample fans out to every profiler on the isolate, so
  // both profiles receive each of these samples.
  function->Call(env.local(), env.local()->Global(), 0, nullptr)
      .ToLocalChecked();

  v8::CpuProfile* profile_a = profiler_a->StopProfiling(name_a);
  v8::CpuProfile* profile_b = profiler_b->StopProfiling(name_b);
  CHECK(profile_a);
  CHECK(profile_b);

  // Each profile must contain only its own sentinel — confirming the
  // extractor is scoped to its CpuProfiler instance.
  CHECK_GE(profile_a->GetSamplesCount(), kCollectSampleCount);
  for (int i = 0; i < profile_a->GetSamplesCount(); ++i) {
    CHECK_EQ(kExtractorASentinel, profile_a->GetSampleContext(i));
  }
  CHECK_GE(profile_b->GetSamplesCount(), kCollectSampleCount);
  for (int i = 0; i < profile_b->GetSamplesCount(); ++i) {
    CHECK_EQ(kExtractorBSentinel, profile_b->GetSampleContext(i));
  }

  profile_a->Delete();
  profile_b->Delete();
  profiler_a->Dispose();
  profiler_b->Dispose();
}

// Tests that the extractor installed on a CpuProfiler is read anew each time
// it starts profiling, so it can be replaced or removed between sessions.
TEST_F(CpuProfilerTest, SampleContextExtractorReplaced) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(sample_context_extractor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  ProfilerHelper helper(env.local());
  struct {
    v8::SampleContextExtractor extractor;
    void* expected;
  } const sessions[] = {
      {&ExtractorA, kExtractorASentinel},
      {&ExtractorB, kExtractorBSentinel},
      {nullptr, nullptr},
  };
  for (const auto& session : sessions) {
    v8::CpuProfile* profile = helper.Run(
        function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
        v8::CpuProfilingOptions::kNoSampleLimit, v8::Local<v8::Context>(),
        session.extractor);
    CHECK_GE(profile->GetSamplesCount(), kCollectSampleCount);
    for (int i = 0; i < profile->GetSamplesCount(); ++i) {
      CHECK_EQ(session.expected, profile->GetSampleContext(i));
    }
    profile->Delete();
  }
}

// Tests that the extractor keeps being invoked for as long as the CpuProfiler
// records any profile, including after the profile that was active when it
// started profiling has stopped.
TEST_F(CpuProfilerTest, SampleContextExtractorOutlivesFirstProfile) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  InstallCollectSampleFunction(env.local());
  CompileRun(sample_context_extractor_test_source);
  v8::Local<v8::Function> function = GetFunction(env.local(), "start");

  v8::CpuProfiler* profiler = v8::CpuProfiler::New(env.isolate());
  profiler->SetSampleContextExtractor(&ExtractorA);

  v8::Local<v8::String> first = v8_str("first");
  v8::Local<v8::String> second = v8_str("second");
  CHECK(profiler->Start(first, /* record_samples */ true).status ==
        v8::CpuProfilingStatus::kStarted);
  CHECK(profiler->Start(second, /* record_samples */ true).status ==
        v8::CpuProfilingStatus::kStarted);
  profiler->StopProfiling(first)->Delete();

  function->Call(env.local(), env.local()->Global(), 0, nullptr)
      .ToLocalChecked();

  // Stopping the last profile drains all samples still queued for it.
  v8::CpuProfile* profile = profiler->StopProfiling(second);
  CHECK(profile);
  CHECK_GE(profile->GetSamplesCount(), kCollectSampleCount);
  for (int i = 0; i < profile->GetSamplesCount(); ++i) {
    CHECK_EQ(kExtractorASentinel, profile->GetSampleContext(i));
  }
  profile->Delete();
  profiler->Dispose();
}

// Tests that when a native context that's being filtered is moved, we continue
// to track its execution.
TEST_F(CpuProfilerTest, ContextFilterMovedNativeContext) {
  i::v8_flags.allow_natives_syntax.Set(true);
  ManualGCScope manual_gc_scope(i_isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  LocalContext env;
  i::HandleScope scope(env.i_isolate());

  {
    // Install CollectSample callback for more deterministic sampling.
    InstallCollectSampleFunction(env.local());

    // Install a function that triggers the native context to be moved.
    v8::Local<v8::FunctionTemplate> move_func_template =
        v8::FunctionTemplate::New(
            env.isolate(), [](const v8::FunctionCallbackInfo<v8::Value>& info) {
              i::Isolate* isolate =
                  reinterpret_cast<i::Isolate*>(info.GetIsolate());
              i::ForceEvacuationCandidate(
                  i::NormalPage::FromHeapObject(isolate->raw_native_context()));
              i::InvokeMajorGC(isolate);
            });
    v8::Local<v8::Function> move_func =
        move_func_template->GetFunction(env.local()).ToLocalChecked();
    move_func->SetName(v8_str("ForceNativeContextMove"));
    env->Global()
        ->Set(env.local(), v8_str("ForceNativeContextMove"), move_func)
        .FromJust();

    ProfilerHelper helper(env.local());
    CompileRun(R"(
      function start() {
        ForceNativeContextMove();
        CollectSample();
      }
    )");
    v8::Local<v8::Function> function = GetFunction(env.local(), "start");

    v8::CpuProfile* profile = helper.Run(
        function, nullptr, 0, 0, 0, v8::CpuProfilingMode::kLeafNodeLineNumbers,
        v8::CpuProfilingOptions::kNoSampleLimit, env.local());
    const v8::CpuProfileNode* root = profile->GetTopDownRoot();
    const v8::CpuProfileNode* start_node = FindChild(root, "start");
    CHECK(start_node);

    // Verify that after moving the native context, CollectSample is still
    // recorded.
    const v8::CpuProfileNode* callback_node =
        FindChild(start_node, "CollectSample");
    CHECK(callback_node);
  }
}

enum class EntryCountMode { kAll, kOnlyInlined };

// Count the number of unique source positions.
int GetSourcePositionEntryCount(i::Isolate* isolate, const char* source,
                                EntryCountMode mode = EntryCountMode::kAll) {
  std::unordered_set<int64_t> raw_position_set;
  i::DirectHandle<i::JSFunction> function =
      i::Cast<i::JSFunction>(v8::Utils::OpenDirectHandle(*CompileRun(source)));
  if (function->ActiveTierIsIgnition(isolate)) return -1;
  i::DirectHandle<i::Code> code(function->code(isolate), isolate);
  i::SourcePositionTableIterator iterator(
      CheckedCast<TrustedByteArray>(code->source_position_table()));

  while (!iterator.done()) {
    if (mode == EntryCountMode::kAll ||
        iterator.source_position().isInlined()) {
      raw_position_set.insert(iterator.source_position().raw());
    }
    iterator.Advance();
  }
  return static_cast<int>(raw_position_set.size());
}

TEST_F(CpuProfilerUninitializedTest, DetailedSourcePositionAPI) {
  i::v8_flags.detailed_line_info.Set(false);
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);

  const char* source =
      "function fib(i) {"
      "  if (i <= 1) return 1; "
      "  return fib(i - 1) +"
      "         fib(i - 2);"
      "}"
      "%PrepareFunctionForOptimization(fib);\n"
      "fib(5);"
      "%OptimizeFunctionOnNextCall(fib);"
      "fib(5);"
      "fib";
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);

    CHECK(!i_isolate->NeedsSourcePositionTables());

    int non_detailed_positions = GetSourcePositionEntryCount(i_isolate, source);

    v8::CpuProfiler::UseDetailedSourcePositionsForProfiling(isolate);
    CHECK(i_isolate->NeedsSourcePositionTables());

    int detailed_positions = GetSourcePositionEntryCount(i_isolate, source);

    CHECK((non_detailed_positions == -1 && detailed_positions == -1) ||
          non_detailed_positions <= detailed_positions);
  }

  isolate->Dispose();
}

TEST_F(CpuProfilerUninitializedTest, DetailedSourcePositionAPI_Inlining) {
  i::v8_flags.detailed_line_info.Set(false);
  i::v8_flags.turbo_inlining.Set(true);
  i::v8_flags.stress_inline.Set(true);
  i::v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = DefaultArrayBufferAllocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);

  const char* source = R"(
    function foo(x) {
      return bar(x) + 1;
    }

    function bar(x) {
      var y = 1;
      for (var i = 0; i < x; ++i) {
        y = y * x;
      }
      return x;
    }

    %EnsureFeedbackVectorForFunction(bar);
    %PrepareFunctionForOptimization(foo);
    foo(5);
    %OptimizeFunctionOnNextCall(foo);
    foo(5);
    foo;
  )";

  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);

    CHECK(!i_isolate->NeedsSourcePositionTables());

    int non_detailed_positions =
        GetSourcePositionEntryCount(i_isolate, source, EntryCountMode::kAll);
    int non_detailed_inlined_positions = GetSourcePositionEntryCount(
        i_isolate, source, EntryCountMode::kOnlyInlined);

    v8::CpuProfiler::UseDetailedSourcePositionsForProfiling(isolate);
    CHECK(i_isolate->NeedsSourcePositionTables());

    int detailed_positions =
        GetSourcePositionEntryCount(i_isolate, source, EntryCountMode::kAll);
    int detailed_inlined_positions = GetSourcePositionEntryCount(
        i_isolate, source, EntryCountMode::kOnlyInlined);

    if (non_detailed_positions == -1) {
      CHECK_EQ(non_detailed_positions, detailed_positions);
    } else {
      CHECK_LE(non_detailed_positions, detailed_positions);
      CHECK_LE(non_detailed_inlined_positions, detailed_inlined_positions);
    }
  }

  isolate->Dispose();
}

#if !defined(V8_LITE_MODE) && !defined(USE_SIMULATOR) && \
    defined(V8_ENABLE_TURBOFAN)
constexpr v8::EmbedderDataTypeTag kFastApiReceiverTag = 1;

struct FastApiReceiver {
  static void FastCallback(v8::Local<v8::Object> receiver_obj, int argument,
                           v8::FastApiCallbackOptions& options) {
    CHECK(IsValidUnwrapObject(*receiver_obj));
    FastApiReceiver* receiver =
        GetInternalField<FastApiReceiver>(*receiver_obj, kFastApiReceiverTag);

    receiver->result_ |= ApiCheckerResult::kFastCalled;

    // Artificially slow down the callback with a predictable amount of time.
    // This ensures the test has a relatively stable run time on various
    // platforms and protects it from flakyness.
    v8::base::OS::Sleep(v8::base::TimeDelta::FromMilliseconds(100));
  }

  static void SlowCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
    v8::Object* receiver_obj = *info.This();
    if (!IsValidUnwrapObject(receiver_obj)) {
      info.GetIsolate()->ThrowError("Called with a non-object.");
      return;
    }
    FastApiReceiver* receiver =
        GetInternalField<FastApiReceiver>(receiver_obj, kFastApiReceiverTag);

    receiver->result_ |= ApiCheckerResult::kSlowCalled;
  }

  bool DidCallFast() const { return (result_ & ApiCheckerResult::kFastCalled); }
  bool DidCallSlow() const { return (result_ & ApiCheckerResult::kSlowCalled); }

  ApiCheckerResultFlags result_ = ApiCheckerResult::kNotCalled;
};
#endif  // !defined(V8_LITE_MODE) && !defined(USE_SIMULATOR) &&
        // defined(V8_ENABLE_TURBOFAN)

#if !defined(V8_LITE_MODE) &&                                     \
    (defined(V8_ENABLE_TURBOFAN) || defined(V8_ENABLE_MAGLEV)) && \
    !defined(USE_SIMULATOR)
v8::Local<v8::Function> CreateApiCode(LocalContext* env) {
  const char* foo_name = "foo";
  const char* script =
      "function foo(arg) {"
      "  for (let i = 0; i < arg; ++i) { receiver.api_func(i); }"
      "}"
      "%PrepareFunctionForOptimization(foo);"
      "foo(42); foo(42);"
      "%OptimizeFunctionOnNextCall(foo);";
  CompileRun(script);

  return GetFunction(env->local(), foo_name);
}
#endif  // !defined(V8_LITE_MODE) &&
        // (defined(V8_ENABLE_TURBOFAN) || defined(V8_ENABLE_MAGLEV)) &&
        // !defined(USE_SIMULATOR)

TEST_F(CpuProfilerTest, CanStartStopProfilerWithTitlesAndIds) {
  TestSetup test_setup;
  LocalContext env;
  i::Isolate* isolate = env.i_isolate();
  i::HandleScope scope(isolate);

  CpuProfiler profiler(isolate, kDebugNaming, kLazyLogging);
  ProfilerId anonymous_id_1 = profiler.StartProfiling().id;
  ProfilerId title_id = profiler.StartProfiling("title").id;
  ProfilerId anonymous_id_2 = profiler.StartProfiling().id;

  CHECK_NE(anonymous_id_1, title_id);
  CHECK_NE(anonymous_id_1, anonymous_id_2);
  CHECK_NE(anonymous_id_2, title_id);

  CpuProfile* profile_with_title = profiler.StopProfiling("title");
  CHECK(profile_with_title);
  CHECK_EQ(title_id, profile_with_title->id());

  CpuProfile* profile_with_id = profiler.StopProfiling(anonymous_id_1);
  CHECK(profile_with_id);
  CHECK_EQ(anonymous_id_1, profile_with_id->id());

  CpuProfile* profile_with_id_2 = profiler.StopProfiling(anonymous_id_2);
  CHECK(profile_with_id_2);
  CHECK_EQ(anonymous_id_2, profile_with_id_2->id());
}

TEST_F(CpuProfilerTest, NoProfilingProtectorCPUProfiler) {
#if !defined(V8_LITE_MODE) &&                                     \
    (defined(V8_ENABLE_TURBOFAN) || defined(V8_ENABLE_MAGLEV)) && \
    !defined(USE_SIMULATOR)
  if (i::v8_flags.jitless) return;

#ifdef V8_ENABLE_TURBOFAN
  FLAG_SCOPE(turbofan);
#endif
#ifdef V8_ENABLE_MAGLEV
  FLAG_SCOPE(maglev);
#endif
  FLAG_SCOPE(allow_natives_syntax);

  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  i::HandleScope scope(i_isolate);

  Local<v8::FunctionTemplate> receiver_templ = v8::FunctionTemplate::New(
      isolate,
      [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        CHECK(i::ValidateCallbackInfo(info));
        // Artificially slow down the callback with a predictable amount of
        // time. This ensures the test has a relatively stable run time on
        // various platforms and protects it from flakyness.
        v8::base::OS::Sleep(v8::base::TimeDelta::FromMilliseconds(100));
      },
      v8::Local<v8::Value>(), v8::Local<v8::Signature>(), 1,
      v8::ConstructorBehavior::kThrow, v8::SideEffectType::kHasSideEffect);

  v8::Local<v8::ObjectTemplate> object_template =
      v8::ObjectTemplate::New(isolate);
  const char* api_func_str = "api_func";
  object_template->Set(isolate, api_func_str, receiver_templ);

  v8::Local<v8::Object> object =
      object_template->NewInstance(env.local()).ToLocalChecked();

  env->Global()->Set(env.local(), v8_str("receiver"), object).Check();

  // Prepare the code.
  v8::Local<v8::Function> function = CreateApiCode(&env);
  DirectHandle<JSFunction> i_function =
      Cast<JSFunction>(v8::Utils::OpenDirectHandle(*function));

  CHECK(!i_function->code(i_isolate)->is_optimized_code());
  CompileRun("foo(42);");

  DirectHandle<Code> code(i_function->code(i_isolate), i_isolate);
  CHECK(code->is_optimized_code());
  CHECK(!code->marked_for_deoptimization());
  CHECK(Protectors::IsNoProfilingIntact(i_isolate));

  // Setup and start CPU profiler.
  int num_runs_arg = 100;
  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), num_runs_arg)};
  ProfilerHelper helper(env.local(), kEagerLogging);
  // Run some code to ensure that interrupt request that should invalidate
  // NoProfilingProtector is processed.
  CompileRun("(function () {})();");

  // Enabling of the profiler should trigger code deoptimization.
  CHECK(!Protectors::IsNoProfilingIntact(i_isolate));
  CHECK(code->marked_for_deoptimization());

  // Optimize function again, now it should be compiled with support for
  // Api functions profiling.
  CompileRun("%OptimizeFunctionOnNextCall(foo); foo(55);");

  unsigned external_samples = 1000;
  v8::CpuProfile* profile =
      helper.Run(function, args, arraysize(args), 0, external_samples);

  // Check that generated profile has the expected structure.
  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* foo_node = GetChild(env.local(), root, "foo");
  const v8::CpuProfileNode* api_func_node =
      GetChild(env.local(), foo_node, api_func_str);
  CHECK_NOT_NULL(api_func_node);
  CHECK_EQ(api_func_node->GetSourceType(), CpuProfileNode::kCallback);
  // Ensure the API function frame appears only once in the stack trace.
  const v8::CpuProfileNode* api_func_node2 =
      FindChild(env.local(), api_func_node, api_func_str);
  CHECK_NULL(api_func_node2);

  int foo_ticks = foo_node->GetHitCount();
  int api_func_ticks = api_func_node->GetHitCount();
  // Check that at least 80% of the samples in foo hit the fast callback.
  CHECK_LE(foo_ticks, api_func_ticks * 0.2);
  // The following constant in the CHECK is because above we expect at least
  // 1000 samples with EXTERNAL type (see external_samples). Since the only
  // thing that generates those kind of samples is the fast callback, then
  // we're supposed to have close to 1000 ticks in its node. Since the CPU
  // profiler is nondeterministic, we've allowed for some slack, otherwise
  // this could be 1000 instead of 800.
  CHECK_GE(api_func_ticks, 800);

  profile->Delete();
#endif  // !defined(V8_LITE_MODE) &&
        // (defined(V8_ENABLE_TURBOFAN) || defined(V8_ENABLE_MAGLEV))
}

TEST_F(CpuProfilerTest, FastApiCPUProfiler) {
#if !defined(V8_LITE_MODE) && !defined(USE_SIMULATOR) && \
    defined(V8_ENABLE_TURBOFAN)
  // None of the following configurations include JSCallReducer.
  if (i::v8_flags.jitless) return;

  FLAG_SCOPE(turbofan);
  FLAG_SCOPE(turbo_fast_api_calls);
  FLAG_SCOPE(allow_natives_syntax);
  FLAG_VALUE_SCOPE(prof_browser_mode, false);
#if V8_ENABLE_MAGLEV
  FLAG_VALUE_SCOPE(maglev, false);
  FLAG_VALUE_SCOPE(optimize_on_next_call_optimizes_to_maglev, false);
#endif

  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);

  i::HandleScope scope(i_isolate);

  // Setup the fast call.
  FastApiReceiver receiver;

  v8::TryCatch try_catch(isolate);

  v8::CFunction c_func = v8::CFunction::Make(FastApiReceiver::FastCallback);

  Local<v8::FunctionTemplate> receiver_templ = v8::FunctionTemplate::New(
      isolate, FastApiReceiver::SlowCallback, v8::Local<v8::Value>(),
      v8::Local<v8::Signature>(), 1, v8::ConstructorBehavior::kThrow,
      v8::SideEffectType::kHasSideEffect, &c_func);

  v8::Local<v8::ObjectTemplate> object_template =
      v8::ObjectTemplate::New(isolate);
  object_template->SetInternalFieldCount(kV8WrapperObjectIndex + 1);
  const char* api_func_str = "api_func";
  object_template->Set(isolate, api_func_str, receiver_templ);

  v8::Local<v8::Object> object =
      object_template->NewInstance(env.local()).ToLocalChecked();

  object->SetAlignedPointerInInternalField(kV8WrapperObjectIndex,
                                           reinterpret_cast<void*>(&receiver),
                                           kFastApiReceiverTag);

  int num_runs_arg = 100;
  env->Global()->Set(env.local(), v8_str("receiver"), object).Check();

  // Prepare the code.
  v8::Local<v8::Function> function = CreateApiCode(&env);

  // Setup and start CPU profiler.
  v8::Local<v8::Value> args[] = {v8::Integer::New(env.isolate(), num_runs_arg)};
  ProfilerHelper helper(env.local(), kEagerLogging);
  // TODO(mslekova): We could tweak the following count to reduce test
  // runtime, while still keeping the test stable.
  unsigned external_samples = 1000;
  v8::CpuProfile* profile =
      helper.Run(function, args, arraysize(args), 0, external_samples);

  // Check if the fast and slow callbacks got executed.
  CHECK(receiver.DidCallFast());
  CHECK(receiver.DidCallSlow());
  CHECK(!try_catch.HasCaught());

  // Check that generated profile has the expected structure.
  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* foo_node = GetChild(env.local(), root, "foo");
  const v8::CpuProfileNode* api_func_node =
      GetChild(env.local(), foo_node, api_func_str);
  CHECK_NOT_NULL(api_func_node);
  CHECK_EQ(api_func_node->GetSourceType(), CpuProfileNode::kCallback);
  // Ensure the API function frame appears only once in the stack trace.
  const v8::CpuProfileNode* api_func_node2 =
      FindChild(env.local(), api_func_node, api_func_str);
  CHECK_NULL(api_func_node2);

  // Check that the CodeEntry is the expected one, i.e. the fast callback.
  CodeEntry* code_entry =
      reinterpret_cast<const ProfileNode*>(api_func_node)->entry();
  InstructionStreamMap* instruction_stream_map =
      reinterpret_cast<CpuProfile*>(profile)
          ->cpu_profiler()
          ->code_map_for_test();
  CodeEntry* expected_code_entry = instruction_stream_map->FindEntry(
      reinterpret_cast<Address>(c_func.GetAddress()));
  CHECK_EQ(code_entry, expected_code_entry);

  int foo_ticks = foo_node->GetHitCount();
  int api_func_ticks = api_func_node->GetHitCount();
  // Check that at least 80% of the samples in foo hit the fast callback.
  CHECK_LE(foo_ticks, api_func_ticks * 0.2);
  // The following constant in the CHECK is because above we expect at least
  // 1000 samples with EXTERNAL type (see external_samples). Since the only
  // thing that generates those kind of samples is the fast callback, then
  // we're supposed to have close to 1000 ticks in its node. Since the CPU
  // profiler is nondeterministic, we've allowed for some slack, otherwise
  // this could be 1000 instead of 800.
  CHECK_GE(api_func_ticks, 800);

  profile->Delete();
#endif  // !defined(V8_LITE_MODE) && !defined(USE_SIMULATOR) &&
        // defined(V8_ENABLE_TURBOFAN)
}

TEST_F(CpuProfilerTest, FastApiReentryCPUProfiler) {
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  if (i::v8_flags.jitless || i::v8_flags.disable_optimizing_compilers) return;

  FLAG_SCOPE(turbofan);
  FLAG_SCOPE(turbo_fast_api_calls);
  FLAG_SCOPE(allow_natives_syntax);
#if V8_ENABLE_MAGLEV
  FLAG_VALUE_SCOPE(maglev, false);
  FLAG_VALUE_SCOPE(optimize_on_next_call_optimizes_to_maglev, false);
  FLAG_VALUE_SCOPE(maglev_as_top_tier, false);
#endif
  FLAG_VALUE_SCOPE(turbolev, false);
  FLAG_VALUE_SCOPE(turbolev_future, false);
  FLAG_VALUE_SCOPE(force_slow_path, false);
  FLAG_VALUE_SCOPE(deopt_every_n_times, 0);

  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  v8::HandleScope scope(isolate);

  static constexpr v8::ExternalPointerTypeTag kReentryStateTag = 20;

  struct ReentryState {
    v8::Global<v8::Function> inner_fn;
    ProfilerEventsProcessor* processor = nullptr;
    bool called_fast = false;
    bool called_slow = false;
    bool sampled_inner = false;

    static void FastCallback(v8::Local<v8::Object> receiver_obj, int arg,
                             v8::FastApiCallbackOptions& options) {
      v8::Isolate* isolate = options.isolate;
      v8::HandleScope handle_scope(isolate);
      auto* state = reinterpret_cast<ReentryState*>(
          v8::External::Cast(*options.data)->Value(kReentryStateTag));
      state->called_fast = true;
      // Sample directly inside the fast API call (top frame is InFastCCall).
      state->processor->AddCurrentStack(true);
      // Re-enter JS; inner() will trigger another sample across the EntryFrame.
      v8::Local<v8::Context> context = isolate->GetCurrentContext();
      state->inner_fn.Get(isolate)
          ->Call(context, v8::Undefined(isolate), 0, nullptr)
          .ToLocalChecked();
    }

#ifdef V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS
    static v8::AnyCType FastCallbackPatch(v8::AnyCType receiver,
                                          v8::AnyCType arg,
                                          v8::AnyCType options) {
      v8::AnyCType ret;
      FastCallback(receiver.object_value, arg.int32_value,
                   *options.options_value);
      return ret;
    }
#endif  // V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS

    static void SlowCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto* state = reinterpret_cast<ReentryState*>(
          v8::External::Cast(*info.Data())->Value(kReentryStateTag));
      state->called_slow = true;
    }

    static void TakeSample(const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto* state = reinterpret_cast<ReentryState*>(
          v8::External::Cast(*info.Data())->Value(kReentryStateTag));
      state->processor->AddCurrentStack(true);
      state->sampled_inner = true;
    }
  };

  ReentryState state;
  v8::Local<v8::External> state_ext =
      v8::External::New(isolate, &state, kReentryStateTag);
#ifdef V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS
  static v8::CFunction c_func = v8::CFunction::Make(
      ReentryState::FastCallback, ReentryState::FastCallbackPatch);
#else
  static v8::CFunction c_func = v8::CFunction::Make(ReentryState::FastCallback);
#endif

  v8::Local<v8::FunctionTemplate> api_func_templ = v8::FunctionTemplate::New(
      isolate, ReentryState::SlowCallback, state_ext,
      v8::Local<v8::Signature>(), 1, v8::ConstructorBehavior::kThrow,
      v8::SideEffectType::kHasSideEffect, &c_func);
  v8::Local<v8::ObjectTemplate> receiver_templ =
      v8::ObjectTemplate::New(isolate);
  receiver_templ->Set(isolate, "api_func", api_func_templ);
  v8::Local<v8::Object> receiver_obj =
      receiver_templ->NewInstance(env.local()).ToLocalChecked();
  env->Global()->Set(env.local(), v8_str("receiver"), receiver_obj).Check();

  v8::Local<v8::Function> take_sample_fn =
      v8::Function::New(env.local(), ReentryState::TakeSample, state_ext)
          .ToLocalChecked();
  env->Global()->Set(env.local(), v8_str("takeSample"), take_sample_fn).Check();

  CompileRun(
      "function inner() { takeSample(); }\n"
      "function foo() { receiver.api_func(1); }\n"
      "function outer() { foo(); }\n"
      "%NeverOptimizeFunction(inner);\n"
      "%NeverOptimizeFunction(outer);\n"
      "%PrepareFunctionForOptimization(foo);\n"
      "foo(); foo();\n"
      "%OptimizeFunctionOnNextCall(foo);\n");

  state.inner_fn.Reset(isolate, GetFunction(env.local(), "inner"));
  v8::Local<v8::Function> outer_fn = GetFunction(env.local(), "outer");

  v8::CpuProfiler* cpu_profiler =
      v8::CpuProfiler::New(isolate, v8::kDebugNaming, v8::kEagerLogging);
  v8::Local<v8::String> profile_name = v8_str("fast_api_reentry");
  cpu_profiler->StartProfiling(profile_name);
  state.processor =
      reinterpret_cast<i::CpuProfiler*>(cpu_profiler)->processor();

  outer_fn->Call(env.local(), v8::Undefined(isolate), 0, nullptr)
      .ToLocalChecked();

  v8::CpuProfile* profile = cpu_profiler->StopProfiling(profile_name);
  CHECK_NOT_NULL(profile);
  CHECK(state.called_slow);
  CHECK(state.called_fast);
  CHECK(state.sampled_inner);

  const v8::CpuProfileNode* root = profile->GetTopDownRoot();
  const v8::CpuProfileNode* outer_node = GetChild(env.local(), root, "outer");
  const v8::CpuProfileNode* foo_node = GetChild(env.local(), outer_node, "foo");
#if !defined(USE_SIMULATOR)
  // Sample taken directly in the fast API callback. On simulator builds,
  // kFastApiCallTarget stores the redirected simulator trampoline address
  // rather than the raw C++ callback address registered in the profiler code
  // map (see FastApiCPUProfiler).
  const v8::CpuProfileNode* api_func_node =
      GetChild(env.local(), foo_node, "api_func");
  CHECK_EQ(api_func_node->GetSourceType(), v8::CpuProfileNode::kCallback);
#endif  // !defined(USE_SIMULATOR)
  // Sample taken inside re-entrant JS must unwind past the EntryFrame into
  // foo and outer rather than truncating at the EntryFrame.
  const v8::CpuProfileNode* inner_node =
      GetChild(env.local(), foo_node, "inner");
  CHECK_NOT_NULL(inner_node);
  CHECK_NULL(FindChild(env.local(), root, "inner"));

  profile->Delete();
  cpu_profiler->Dispose();
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
}

TEST_F(CpuProfilerTest, BytecodeFlushEventsEagerLogging) {
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(false);
  v8_flags.optimize_for_size.Set(false);
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
#ifdef V8_ENABLE_SPARKPLUG
  v8_flags.always_sparkplug.Set(false);
#endif  // V8_ENABLE_SPARKPLUG
  v8_flags.flush_bytecode.Set(true);
  v8_flags.allow_natives_syntax.Set(true);

  // This test is not compatible with conservative stack scanning, as it
  // expects that the compilation cache is flushed after a number of GCs.
  if (v8_flags.conservative_stack_scanning) return;

  TestSetup test_setup;
  v8::Isolate* isolate = this->isolate();
  Isolate* i_isolate = this->i_isolate();
  ManualGCScope manual_gc_scope(i_isolate);
  Factory* factory = i_isolate->factory();

  CpuProfiler profiler(i_isolate, kDebugNaming, kEagerLogging);
  InstructionStreamMap* instruction_stream_map = profiler.code_map_for_test();

  {
    v8::HandleScope scope(isolate);
    LocalContext env(isolate);
    const char* source =
        "function foo() {"
        "  var x = 42;"
        "  var y = 42;"
        "  var z = x + y;"
        "};"
        "foo()";
    DirectHandle<String> foo_name = factory->InternalizeUtf8String("foo");

    // This compile will add the code to the compilation cache.
    {
      v8::HandleScope inner_scope(isolate);
      CompileRun(source);
    }

    // Check function is compiled.
    DirectHandle<Object> func_value =
        Object::GetProperty(i_isolate, i_isolate->global_object(), foo_name)
            .ToHandleChecked();
    CHECK(IsJSFunction(*func_value));
    DirectHandle<JSFunction> function = Cast<JSFunction>(func_value);
    CHECK(function->shared()->is_compiled());

    Tagged<BytecodeArray> compiled_data =
        function->shared()->GetBytecodeArray(i_isolate);
    i::Address bytecode_start = compiled_data->GetFirstBytecodeAddress();

    CHECK(instruction_stream_map->FindEntry(bytecode_start));

    // The code will survive at least two GCs.
    InvokeMajorGC();
    InvokeMajorGC();
    CHECK(function->shared()->is_compiled());

    i::SharedFunctionInfo::EnsureOldForTesting(function->shared());
    InvokeMajorGC();

    // foo should no longer be in the compilation cache
    CHECK(!function->shared()->is_compiled());
    CHECK(!function->is_compiled(i_isolate));

    CHECK(!instruction_stream_map->FindEntry(bytecode_start));
  }
}

// Ensure that unused code entries are removed after GC with eager logging.
TEST_F(CpuProfilerTest, ClearUnusedWithEagerLogging) {
  ManualGCScope manual_gc(i_isolate());
  TestSetup test_setup;
  i::Isolate* isolate = i_isolate();
  i::HandleScope scope(isolate);
  i::DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate()->heap());

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  ProfilerCodeObserver* code_observer =
      new ProfilerCodeObserver(isolate, storage);

  CpuProfiler profiler(isolate, kDebugNaming, kEagerLogging, profiles, nullptr,
                       nullptr, code_observer);

  InstructionStreamMap* instruction_stream_map = profiler.code_map_for_test();
  size_t initial_size = instruction_stream_map->size();
  size_t profiler_size = profiler.GetEstimatedMemoryUsage();

  {
    // Create and run a new script and function, generating 2 code objects.
    // Do this in a new context, so that some_func isn't retained by the
    // context's global object past this scope.
    i::HandleScope inner_scope(isolate);
    LocalContext env;
    CompileRun(
        "function some_func() {}"
        "some_func();");
    CHECK_GT(instruction_stream_map->size(), initial_size);
    CHECK_GT(profiler.GetEstimatedMemoryUsage(), profiler_size);
    CHECK_GT(profiler.GetAllProfilersMemorySize(isolate), profiler_size);
  }

  // Clear the compilation cache so that there are no more references to the
  // given two functions.
  isolate->compilation_cache()->Clear();

  InvokeMajorGC();

  // Verify that the InstructionStreamMap's size is unchanged post-GC.
  CHECK_EQ(instruction_stream_map->size(), initial_size);
  CHECK_EQ(profiler.GetEstimatedMemoryUsage(), profiler_size);
  CHECK_EQ(profiler.GetAllProfilersMemorySize(isolate), profiler_size);
}

// Ensure that ProfilerCodeObserver doesn't compute estimated size when race
// condition potential
TEST_F(CpuProfilerTest, SkipEstimatedSizeWhenActiveProfiling) {
  ManualGCScope manual_gc(i_isolate());
  TestSetup test_setup;
  i::Isolate* isolate = i_isolate();
  i::HandleScope scope(isolate);

  CodeEntryStorage storage;
  CpuProfilesCollection* profiles = new CpuProfilesCollection(isolate);
  CpuProfiler profiler(isolate, kDebugNaming, kEagerLogging, profiles, nullptr,
                       nullptr, new ProfilerCodeObserver(isolate, storage));

  CHECK_GT(profiler.GetAllProfilersMemorySize(isolate), 0);
  CHECK_GT(profiler.GetEstimatedMemoryUsage(), 0);

  profiler.StartProfiling("");
  CHECK_EQ(profiler.GetAllProfilersMemorySize(isolate), 0);
  CHECK_EQ(profiler.GetEstimatedMemoryUsage(), 0);

  profiler.StopProfiling("");

  CHECK_GT(profiler.GetAllProfilersMemorySize(isolate), 0);
  CHECK_GT(profiler.GetEstimatedMemoryUsage(), 0);
}

TEST_F(CpuProfilerTest, CpuProfileJSONSerialization) {
  LocalContext env;
  v8::HandleScope scope(env.isolate());
  v8::CpuProfiler* cpu_profiler = v8::CpuProfiler::New(env.isolate());

  v8::Local<v8::String> name = v8_str("1");
  cpu_profiler->StartProfiling(name);
  v8::CpuProfile* profile = cpu_profiler->StopProfiling(name);
  CHECK(profile);

  TestJSONStream stream;
  profile->Serialize(&stream, v8::CpuProfile::kJSON);
  profile->Delete();
  cpu_profiler->Dispose();
  CHECK_GT(stream.size(), 0);
  CHECK_EQ(1, stream.eos_signaled());
  auto json = base::UniqueArray<char>::NewForOverwrite(stream.size());
  stream.WriteTo(json.as_span());

  // Verify that snapshot string is valid JSON.
  OneByteResource* json_res = new OneByteResource(json.as_span());
  v8::Local<v8::String> json_string =
      v8::String::NewExternalOneByte(env.isolate(), json_res).ToLocalChecked();
  v8::Local<v8::Context> context = v8::Context::New(env.isolate());
  v8::Local<v8::Value> profile_parse_result =
      v8::JSON::Parse(context, json_string).ToLocalChecked();

  CHECK(!profile_parse_result.IsEmpty());
  CHECK(profile_parse_result->IsObject());

  v8::Local<v8::Object> profile_obj = profile_parse_result.As<v8::Object>();
  CHECK(profile_obj->Get(env.local(), v8_str("nodes"))
            .ToLocalChecked()
            ->IsArray());
  CHECK(profile_obj->Get(env.local(), v8_str("startTime"))
            .ToLocalChecked()
            ->IsNumber());
  CHECK(profile_obj->Get(env.local(), v8_str("endTime"))
            .ToLocalChecked()
            ->IsNumber());
  CHECK(profile_obj->Get(env.local(), v8_str("samples"))
            .ToLocalChecked()
            ->IsArray());
  CHECK(profile_obj->Get(env.local(), v8_str("timeDeltas"))
            .ToLocalChecked()
            ->IsArray());

  CHECK(profile_obj->Get(env.local(), v8_str("startTime"))
            .ToLocalChecked()
            .As<v8::Number>()
            ->Value() > 0);
  CHECK(profile_obj->Get(env.local(), v8_str("endTime"))
            .ToLocalChecked()
            .As<v8::Number>()
            ->Value() > 0);
}

TEST_F(CpuProfilerTest, CpuProfileJSONSerializationWithEscapedStrings) {
  i::v8_flags.allow_natives_syntax.Set(true);
  LocalContext env;
  v8::HandleScope scope(env.isolate());

  // Script URL contains JSON-special characters: double-quote and backslash.
  const char* origin_url = "test/\"quoted\"/\\path.js";
  v8::Local<v8::Script> script = CompileWithOrigin(
      "%NeverOptimizeFunction(foo);\n"
      "function foo() {\n"
      "  var n = 0;\n"
      "  for (var i = 0; i < 1e5; i++) n += i;\n"
      "  return n;\n"
      "}\n",
      origin_url, false);
  CHECK(!script.IsEmpty());
  script->Run(env.local()).ToLocalChecked();

  v8::Local<v8::Function> foo = GetFunction(env.local(), "foo");

  ProfilerHelper helper(env.local());
  v8::CpuProfile* profile = helper.Run(foo, nullptr, 0, 1000);

  // Walk the profile tree to confirm a node with the special URL exists.
  bool found_special_url = false;
  std::vector<const v8::CpuProfileNode*> stack;
  stack.push_back(profile->GetTopDownRoot());
  while (!stack.empty()) {
    const v8::CpuProfileNode* node = stack.back();
    stack.pop_back();
    if (strcmp(node->GetScriptResourceNameStr(), origin_url) == 0) {
      found_special_url = true;
      break;
    }
    for (int i = 0; i < node->GetChildrenCount(); i++) {
      stack.push_back(node->GetChild(i));
    }
  }
  CHECK(found_special_url);

  // If the escaping is broken, json parse will fail
  TestJSONStream stream;
  profile->Serialize(&stream, v8::CpuProfile::kJSON);
  profile->Delete();
  CHECK_GT(stream.size(), 0);
  CHECK_EQ(1, stream.eos_signaled());
  auto json = base::UniqueArray<char>::NewForOverwrite(stream.size());
  stream.WriteTo(json.as_span());

  OneByteResource* json_res = new OneByteResource(json.as_span());
  v8::Local<v8::String> json_string =
      v8::String::NewExternalOneByte(env.isolate(), json_res).ToLocalChecked();
  v8::Local<v8::Context> context = v8::Context::New(env.isolate());
  v8::JSON::Parse(context, json_string).ToLocalChecked();
}

TEST_F(CpuProfilerTest, UnalignedFastCCallFP) {
  LocalContext env;
  Isolate* isolate = i_isolate();

  // We want to construct a fake stack that looks like an EntryFrame,
  // but with an unaligned next_fast_c_call_fp.

  // Allocate some memory to act as our stack.
  constexpr int kStackSize = 1024;
  uint8_t stack[kStackSize];

  Address fp = reinterpret_cast<Address>(&stack[512]);
  Address sp = fp - 128;
  Address pc = reinterpret_cast<Address>(
      isolate->builtins()->code(Builtin::kJSEntry)->instruction_start());

  // Set up the EntryFrame layout.
  // We need frame type to be ENTRY.
  base::Memory<Address>(fp + TypedFrameConstants::kFrameTypeOffset) =
      StackFrame::TypeToMarker(StackFrame::ENTRY);

  // Set up kNextFastCallFrameFPOffset
  base::Memory<Address>(fp + EntryFrameConstants::kNextFastCallFrameFPOffset) =
      fp + 1;  // Unaligned but valid stack address!

  // Set up kNextExitFrameFPOffset to a valid value just in case
  base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
      fp + 128;  // valid-ish

  // Iterate over it.
  StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp, kNullAddress,
                                             sp);

  // Advance should safely terminate because HasValidExitIfEntryFrame will
  // return false when it sees the unaligned fast C call FP, instead of doing an
  // unaligned read.
  while (!it.done()) {
    it.Advance();
  }
}

TEST_F(CpuProfilerTest, UnalignedFramePointer) {
  LocalContext env;
  Isolate* isolate = i_isolate();

  constexpr size_t kStackSize = 1024;
  alignas(Address) std::array<uint8_t, kStackSize> stack{};
  const Address stack_base = reinterpret_cast<Address>(stack.data());
  const Address sp = stack_base + 128;
  const Address fp = stack_base + 512;
  const Address caller_fp = stack_base + 768;
  const Address js_entry_sp = stack_base + kStackSize;
  const Address pc =
      isolate->builtins()->code(Builtin::kJSEntry)->instruction_start();

  // Case 1: Top-most FP register is unaligned (e.g. interrupted in a signal
  // handler or frame-pointer-less C++ code).
  {
    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp + 1, sp,
                                               kNullAddress, js_entry_sp);
    CHECK(it.done());
  }

  // Case 2: Aligned top frame whose saved caller FP slot is unaligned.
  {
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::INTERNAL);
    base::Memory<Address>(fp + CommonFrameConstants::kCallerFPOffset) =
        caller_fp + 1;
    base::Memory<Address>(fp + CommonFrameConstants::kCallerPCOffset) = pc;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    CHECK(it.done());
  }

  // Case 3: EntryFrame whose saved ExitFrame FP points to an unaligned SP.
  {
    const Address exit_fp = caller_fp;
    const Address unaligned_exit_sp = exit_fp - 64 + 1;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = kNullAddress;
    base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
        exit_fp;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::EXIT);
    base::Memory<Address>(exit_fp + ExitFrameConstants::kSPOffset) =
        unaligned_exit_sp;
    base::WriteUnalignedValue<Address>(unaligned_exit_sp - kPCOnStackSize, pc);

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    CHECK(it.done());
  }

  // Case 4: Unaligned IsolateData::fast_c_call_caller_fp.
  {
    const Address unaligned_fp = fp + 1;
    base::Memory<Address>(
        isolate->isolate_data()->fast_c_call_caller_pc_address()) = pc;
    base::Memory<Address>(
        isolate->isolate_data()->fast_c_call_caller_fp_address()) =
        unaligned_fp;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, unaligned_fp, sp,
                                               kNullAddress, js_entry_sp);
    base::Memory<Address>(
        isolate->isolate_data()->fast_c_call_caller_fp_address()) =
        kNullAddress;
    base::Memory<Address>(
        isolate->isolate_data()->fast_c_call_caller_pc_address()) =
        kNullAddress;
    CHECK(it.done());
  }

  // Case 5: Frameless bytecode handler PC with unaligned SP (and no LR).
  {
    const Address unaligned_sp = sp + 1;
    const EmbeddedData embedded_data = EmbeddedData::FromBlob(isolate);
    const Address bytecode_handler_pc =
        embedded_data.InstructionStartOf(Builtin::kFirstBytecodeHandler);
    const Address interp_entry_pc =
        embedded_data.InstructionStartOf(Builtin::kInterpreterEnterAtBytecode);
    base::WriteUnalignedValue<Address>(unaligned_sp, interp_entry_pc);

    StackFrameIteratorForProfilerForTesting it(isolate, bytecode_handler_pc, fp,
                                               unaligned_sp, kNullAddress,
                                               js_entry_sp);
    CHECK(it.done());
  }
}

TEST_F(CpuProfilerTest, InvalidEntryAndExitFramesInStackWalk) {
  LocalContext env;
  Isolate* isolate = i_isolate();

  constexpr size_t kStackSize = 2048;
  alignas(Address) std::array<uint8_t, kStackSize> stack{};
  const Address stack_base = reinterpret_cast<Address>(stack.data());
  const Address sp = stack_base + 384;
  const Address fp = stack_base + 896;
  const Address caller_fp = stack_base + 1408;
  const Address js_entry_sp = stack_base + kStackSize - kSystemPointerSize;
  const Address pc =
      isolate->builtins()->code(Builtin::kJSEntry)->instruction_start() + 16;

  // Case 1: EntryFrame and ConstructEntryFrame with valid aligned
  // next_fast_c_call_fp and null next_fast_c_call_pc (e.g. interrupted
  // mid-prologue or misclassified frame).
  for (StackFrame::Type entry_type :
       {StackFrame::ENTRY, StackFrame::CONSTRUCT_ENTRY}) {
    stack.fill(0);
    const Address exit_sp = caller_fp - 64;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(entry_type);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = caller_fp;
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFramePCOffset) = kNullAddress;
    base::Memory<Address>(caller_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::EXIT);
    base::Memory<Address>(caller_fp + ExitFrameConstants::kSPOffset) = exit_sp;
    base::Memory<Address>(exit_sp - kPCOnStackSize) = pc;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }

  // Case 2: EntryFrame interrupted before fast-C-call or exit-frame FP slots
  // are pushed below FP (sp lies above those slots), with a valid ExitFrame
  // populated at kNextExitFrameFPOffset.
  {
    stack.fill(0);
    const Address partial_sp = fp + StandardFrameConstants::kFunctionOffset;
    const Address exit_fp = caller_fp;
    const Address exit_sp = exit_fp - 64;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = kNullAddress;
    base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
        exit_fp;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::EXIT);
    base::Memory<Address>(exit_fp + ExitFrameConstants::kSPOffset) = exit_sp;
    base::Memory<Address>(exit_sp - kPCOnStackSize) = pc;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kCallerFPOffset) =
        kNullAddress;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, partial_sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }

  // Case 3: EntryFrame whose next_fast_c_call_fp equals sp so reading
  // kFunctionOffset from next_fast_c_call_fp would fall below low_bound_.
  {
    stack.fill(0);
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(fp +
                          EntryFrameConstants::kNextFastCallFrameFPOffset) = sp;
    base::Memory<Address>(fp +
                          EntryFrameConstants::kNextFastCallFramePCOffset) = pc;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }

  // Case 4: IsolateData::fast_c_call_caller_fp is set while
  // fast_c_call_caller_pc is still null.
  {
    struct ScopedFastCCallState {
      IsolateData* data;
      Address saved_fp;
      Address saved_pc;
      ~ScopedFastCCallState() {
        base::Memory<Address>(data->fast_c_call_caller_fp_address()) = saved_fp;
        base::Memory<Address>(data->fast_c_call_caller_pc_address()) = saved_pc;
      }
    } restore{isolate->isolate_data(),
              isolate->isolate_data()->fast_c_call_caller_fp(),
              isolate->isolate_data()->fast_c_call_caller_pc()};

    base::Memory<Address>(
        isolate->isolate_data()->fast_c_call_caller_pc_address()) =
        kNullAddress;
    base::Memory<Address>(
        isolate->isolate_data()->fast_c_call_caller_fp_address()) = fp;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }

  // Case 5: EntryFrame with ExitFrame whose PC slot lies below sp or is null.
  {
    stack.fill(0);
    const Address exit_fp = caller_fp;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = kNullAddress;
    base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
        exit_fp;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::EXIT);
    base::Memory<Address>(exit_fp + ExitFrameConstants::kSPOffset) = sp;
    base::Memory<Address>(sp - kPCOnStackSize) = pc;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }
  {
    stack.fill(0);
    const Address exit_fp = caller_fp;
    const Address exit_sp = exit_fp - 64;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::CONSTRUCT_ENTRY);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = kNullAddress;
    base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
        exit_fp;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::EXIT);
    base::Memory<Address>(exit_fp + ExitFrameConstants::kSPOffset) = exit_sp;
    base::Memory<Address>(exit_sp - kPCOnStackSize) = kNullAddress;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }

  // Case 6: Non-entry frame at high_bound_ where kCallerPCOffset exceeds
  // high_bound_ (both as top frame and when reached via AdvanceOneFrame).
  {
    stack.fill(0);
    base::Memory<Address>(js_entry_sp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::INTERNAL);
    StackFrameIteratorForProfilerForTesting it_top(
        isolate, pc, js_entry_sp, js_entry_sp - 4 * kSystemPointerSize,
        kNullAddress, js_entry_sp);
    EXPECT_TRUE(it_top.done());

    stack.fill(0);
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::INTERNAL);
    base::Memory<Address>(fp + CommonFrameConstants::kCallerFPOffset) =
        js_entry_sp;
    base::Memory<Address>(fp + CommonFrameConstants::kCallerPCOffset) = pc;
    base::Memory<Address>(js_entry_sp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::INTERNAL);
    StackFrameIteratorForProfilerForTesting it_caller(
        isolate, pc, fp, sp, kNullAddress, js_entry_sp);
    EXPECT_TRUE(it_caller.done());
  }

#if V8_ENABLE_WEBASSEMBLY
  // Case 7: EntryFrame pointing to a WASM_EXIT frame whose CallingPC slot is
  // null even though ExitFrameConstants::kSPOffset points to a non-null PC, and
  // truncated WasmLiftoffSetupFrame whose kCallingPCOffset slot lies below sp.
  {
    stack.fill(0);
    const Address exit_fp = caller_fp;
    const Address decoy_sp = exit_fp - 64;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = kNullAddress;
    base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
        exit_fp;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM_EXIT);
    base::Memory<Address>(exit_fp + ExitFrameConstants::kSPOffset) = decoy_sp;
    base::Memory<Address>(decoy_sp - kPCOnStackSize) = pc;
    base::Memory<Address>(exit_fp + WasmExitFrameConstants::kCallingPCOffset) =
        kNullAddress;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    EXPECT_TRUE(it.done());
  }
  {
    stack.fill(0);
    const Address liftoff_sp =
        fp + WasmLiftoffSetupFrameConstants::kCallingPCOffset +
        kSystemPointerSize;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM_LIFTOFF_SETUP);
    base::Memory<Address>(fp + CommonFrameConstants::kCallerFPOffset) =
        caller_fp;
    base::Memory<Address>(fp + CommonFrameConstants::kCallerPCOffset) = pc;
    if constexpr (WasmLiftoffSetupFrameConstants::kCallingPCOffset <
                  StandardFrameConstants::kFunctionOffset) {
      base::Memory<Address>(caller_fp +
                            CommonFrameConstants::kContextOrFrameTypeOffset) =
          StackFrame::TypeToMarker(StackFrame::WASM);
      base::Memory<Address>(caller_fp + CommonFrameConstants::kCallerPCOffset) =
          pc;
    }
    StackFrameIteratorForProfilerForTesting liftoff_it(
        isolate, pc, fp, liftoff_sp, kNullAddress, js_entry_sp);
    EXPECT_TRUE(liftoff_it.done());
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  // Case 8 (Positive guard): Valid EntryFrame unwinding to a valid ExitFrame.
  {
    stack.fill(0);
    const Address exit_fp = caller_fp;
    const Address exit_sp = exit_fp - 64;
    base::Memory<Address>(fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(
        fp + EntryFrameConstants::kNextFastCallFrameFPOffset) = kNullAddress;
    base::Memory<Address>(fp + EntryFrameConstants::kNextExitFrameFPOffset) =
        exit_fp;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::EXIT);
    base::Memory<Address>(exit_fp + ExitFrameConstants::kSPOffset) = exit_sp;
    base::Memory<Address>(exit_sp - kPCOnStackSize) = pc;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kCallerFPOffset) =
        kNullAddress;
    base::Memory<Address>(exit_fp + ExitFrameConstants::kCallerPCOffset) =
        kNullAddress;

    StackFrameIteratorForProfilerForTesting it(isolate, pc, fp, sp,
                                               kNullAddress, js_entry_sp);
    ASSERT_FALSE(it.done());
    EXPECT_TRUE(it.frame()->is_exit());
    it.Advance();
    EXPECT_TRUE(it.done());
  }
}

#if V8_ENABLE_WEBASSEMBLY
TEST_F(CpuProfilerTest, WasmSecondaryStackSampleBounds) {
  FlagScope<bool> enable_growable_stacks(&v8_flags.wasm_growable_stacks, true);
  LocalContext env;
  Isolate* isolate = i_isolate();

  std::unique_ptr<wasm::StackMemory> stack_a = wasm::StackMemory::New();
  std::unique_ptr<wasm::StackMemory> stack_b = wasm::StackMemory::New();
  wasm::StackMemory* low_stack =
      stack_a->limit() < stack_b->limit() ? stack_a.get() : stack_b.get();
  wasm::StackMemory* high_stack =
      stack_a->limit() < stack_b->limit() ? stack_b.get() : stack_a.get();
  ASSERT_LT(low_stack->base(), high_stack->limit());

  alignas(Address) std::array<uint8_t, 1024> central_stack{};
  const Address central_base = reinterpret_cast<Address>(central_stack.data()) +
                               central_stack.size() - kSystemPointerSize;

  std::unique_ptr<wasm::StackMemory> fallback_parent;
  wasm::StackMemory* parent_stack = isolate->isolate_data()->active_stack();
  if (parent_stack == nullptr) {
    fallback_parent = wasm::StackMemory::New();
    parent_stack = fallback_parent.get();
  }

  struct ScopedStackStateRestore {
    Isolate* isolate;
    wasm::StackMemory* saved_active_stack;
    Address saved_js_entry_sp;
    uint8_t saved_central_flag;
    ~ScopedStackStateRestore() {
      isolate->thread_local_top()->is_on_central_stack_flag_ =
          saved_central_flag;
      *isolate->js_entry_sp_address() = saved_js_entry_sp;
      isolate->isolate_data()->set_active_stack(saved_active_stack);
    }
  } restore{isolate, isolate->isolate_data()->active_stack(),
            *isolate->js_entry_sp_address(),
            isolate->thread_local_top()->is_on_central_stack_flag_};

  high_stack->jmpbuf()->parent = parent_stack;
  high_stack->jmpbuf()->state = wasm::JumpBuffer::Active;
  isolate->isolate_data()->set_active_stack(high_stack);
  *isolate->js_entry_sp_address() = central_base;

  const Address pc =
      isolate->builtins()->code(Builtin::kJSEntry)->instruction_start() + 16;
  const Address trampoline_pc =
      Builtins::EntryOf(Builtin::kWasmReturnFromSegment, isolate);
  std::array<void*, 16> frames{};
  v8::SampleInfo sample_info;

  // 1. Mid-segment-shrink state: active_stack is high_stack (parent segment),
  // while sp is still on low_stack (child segment) and fp points to a relocated
  // linkage slot on high_stack whose parameter slot happens to match ENTRY.
  {
    isolate->thread_local_top()->is_on_central_stack_flag_ = 0;
    const Address child_sp = low_stack->base() - 128;
    const Address relocated_fp = high_stack->base() - 320;
    base::Memory<Address>(relocated_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
    base::Memory<Address>(relocated_fp +
                          EntryFrameConstants::kNextFastCallFrameFPOffset) =
        high_stack->base() - 64;
    base::Memory<Address>(relocated_fp +
                          EntryFrameConstants::kNextFastCallFramePCOffset) =
        kNullAddress;

    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(trampoline_pc);
    regs.sp = reinterpret_cast<void*>(child_sp);
    regs.fp = reinterpret_cast<void*>(relocated_fp);

    EXPECT_FALSE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    EXPECT_EQ(0u, sample_info.frames_count);
  }

  // 2. Trailing kNoAccess guard-page boundary: sp at high_stack->base() or
  // below high_stack->limit() is rejected, and fp at
  // high_stack->base() - kSystemPointerSize does not read into the guard page.
  for (Address bad_sp :
       {high_stack->limit() - kSystemPointerSize, high_stack->base()}) {
    isolate->thread_local_top()->is_on_central_stack_flag_ = 0;
    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(pc);
    regs.sp = reinterpret_cast<void*>(bad_sp);
    regs.fp = reinterpret_cast<void*>(high_stack->base() - 32);

    EXPECT_FALSE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
  }
  {
    isolate->thread_local_top()->is_on_central_stack_flag_ = 0;
    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(pc);
    regs.sp = reinterpret_cast<void*>(high_stack->base() - 128);
    regs.fp = reinterpret_cast<void*>(high_stack->base() - kSystemPointerSize);

    EXPECT_TRUE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    EXPECT_EQ(0u, sample_info.frames_count);
  }

  // 3. Positive guard on active secondary stack: WasmJspiFrame at the base of
  // high_stack (fp = base() - 2 * kSystemPointerSize) and Wasm frames unwind
  // cleanly without reading past usable_base.
  {
    isolate->thread_local_top()->is_on_central_stack_flag_ = 0;
    const Address jspi_fp = high_stack->base() - 2 * kSystemPointerSize;
    const Address caller_wasm_fp = high_stack->base() - 128;
    const Address wasm_fp = high_stack->base() - 256;
    const Address wasm_sp = wasm_fp - 64;
    base::Memory<Address>(jspi_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM_JSPI);
    base::Memory<Address>(jspi_fp + CommonFrameConstants::kCallerFPOffset) =
        kNullAddress;
    base::Memory<Address>(jspi_fp + CommonFrameConstants::kCallerPCOffset) =
        kNullAddress;
    base::Memory<Address>(caller_wasm_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM);
    base::Memory<Address>(caller_wasm_fp +
                          CommonFrameConstants::kCallerFPOffset) = jspi_fp;
    base::Memory<Address>(caller_wasm_fp +
                          CommonFrameConstants::kCallerPCOffset) = pc;
    base::Memory<Address>(wasm_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM);
    base::Memory<Address>(wasm_fp + CommonFrameConstants::kCallerFPOffset) =
        caller_wasm_fp;
    base::Memory<Address>(wasm_fp + CommonFrameConstants::kCallerPCOffset) = pc;

    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(pc);
    regs.sp = reinterpret_cast<void*>(wasm_sp);
    regs.fp = reinterpret_cast<void*>(wasm_fp);

    EXPECT_TRUE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    EXPECT_EQ(1u, sample_info.frames_count);
  }

  // 4. Mid-switch to central stack: is_on_central_stack_flag_ is set while
  // active_stack is still high_stack and sp is inside high_stack.
  {
    isolate->thread_local_top()->is_on_central_stack_flag_ = 1;
    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(pc);
    regs.sp = reinterpret_cast<void*>(high_stack->base() - 128);
    regs.fp = reinterpret_cast<void*>(high_stack->base() - 64);

    EXPECT_FALSE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    EXPECT_EQ(0u, sample_info.frames_count);
  }

  // 4b. Partial InterpretedFrame at low_stack->limit() whose
  // kBytecodeOffsetFromFp slot lies in the leading kNoAccess guard page must
  // fall back to the frame PC without faulting.
  {
    isolate->isolate_data()->set_active_stack(low_stack);
    low_stack->jmpbuf()->parent = parent_stack;
    low_stack->jmpbuf()->state = wasm::JumpBuffer::Active;
    isolate->thread_local_top()->is_on_central_stack_flag_ = 0;

    const EmbeddedData embedded_data = EmbeddedData::FromBlob(isolate);
    const Address bytecode_handler_pc =
        embedded_data.InstructionStartOf(Builtin::kFirstBytecodeHandler) + 16;
    const Address interp_entry_pc =
        embedded_data.InstructionStartOf(Builtin::kInterpreterEntryTrampoline);
    const Address partial_sp = low_stack->limit();
    const Address interp_fp =
        partial_sp + 3 * kSystemPointerSize + CommonFrameConstants::kCPSlotSize;
    base::Memory<Address>(interp_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        kHeapObjectTag;
    base::Memory<Address>(interp_fp + StandardFrameConstants::kFunctionOffset) =
        kHeapObjectTag;
    base::Memory<Address>(interp_fp + CommonFrameConstants::kCallerFPOffset) =
        kNullAddress;
    base::Memory<Address>(interp_fp + CommonFrameConstants::kCallerPCOffset) =
        pc;

    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(bytecode_handler_pc);
    regs.sp = reinterpret_cast<void*>(partial_sp);
    regs.fp = reinterpret_cast<void*>(interp_fp);
    regs.lr = reinterpret_cast<void*>(interp_entry_pc);

    EXPECT_TRUE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    EXPECT_EQ(1u, sample_info.frames_count);
    EXPECT_EQ(reinterpret_cast<void*>(interp_entry_pc), frames[0]);

    isolate->isolate_data()->set_active_stack(high_stack);
  }

  // 5. Positive guard after switching back to central stack: sp, fp, and
  // caller_fp are on the central stack below js_entry_sp.
  {
    isolate->thread_local_top()->is_on_central_stack_flag_ = 1;
    const Address caller_central_fp = central_base - 128;
    const Address central_fp = central_base - 256;
    const Address central_sp = central_fp - 64;
    base::Memory<Address>(central_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM_TO_JS);
    base::Memory<Address>(central_fp + CommonFrameConstants::kCallerFPOffset) =
        caller_central_fp;
    base::Memory<Address>(central_fp + CommonFrameConstants::kCallerPCOffset) =
        pc;
    base::Memory<Address>(caller_central_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::WASM_TO_JS);
    base::Memory<Address>(caller_central_fp +
                          CommonFrameConstants::kCallerFPOffset) = kNullAddress;
    base::Memory<Address>(caller_central_fp +
                          CommonFrameConstants::kCallerPCOffset) = pc;

    v8::RegisterState regs{};
    regs.pc = reinterpret_cast<void*>(pc);
    regs.sp = reinterpret_cast<void*>(central_sp);
    regs.fp = reinterpret_cast<void*>(central_fp);

    EXPECT_TRUE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    EXPECT_EQ(1u, sample_info.frames_count);

    // When C++ runtime code is entered from high_stack via
    // SwitchToTheCentralStackIfNeeded (c_entry_fp on high_stack, sp/fp on
    // central_stack), GetStackSample must not walk native C++ frames on the
    // central stack as V8 frames.
    const Address saved_c_entry_fp = *isolate->c_entry_fp_address();
    *isolate->c_entry_fp_address() = high_stack->base() - 64;
    EXPECT_TRUE(TickSample::GetStackSample(
        isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
        frames.size(), &sample_info, nullptr,
        /*use_simulator_reg_state=*/false));
    *isolate->c_entry_fp_address() = saved_c_entry_fp;
    EXPECT_EQ(0u, sample_info.frames_count);
  }

  // 6. Mid-transition back to the central stack after active_stack and
  // is_on_central_stack_flag_ have flipped, while hardware sp is still on a
  // detached secondary stack (both direct S1 -> S0 and nested S2 -> S1 -> S0).
  if (parent_stack->IsCentral()) {
    const Address central_js_entry_sp = parent_stack->base() - 64;
    const Address detached_secondary_sp = low_stack->base() - 128;
    ASSERT_TRUE(parent_stack->Contains(central_js_entry_sp));
    ASSERT_FALSE(parent_stack->Contains(detached_secondary_sp));
    ASSERT_FALSE(high_stack->Contains(detached_secondary_sp));

    *isolate->js_entry_sp_address() = central_js_entry_sp;
    isolate->thread_local_top()->is_on_central_stack_flag_ = 1;

    // 6a. Direct secondary -> central transition (active_stack == central S0,
    // parent == nullptr, sp still on detached secondary S1).
    isolate->isolate_data()->set_active_stack(parent_stack);
    {
      v8::RegisterState regs{};
      regs.pc = reinterpret_cast<void*>(pc);
      regs.sp = reinterpret_cast<void*>(detached_secondary_sp);
      regs.fp = reinterpret_cast<void*>(low_stack->base() - 64);

      EXPECT_FALSE(TickSample::GetStackSample(
          isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
          frames.size(), &sample_info, nullptr,
          /*use_simulator_reg_state=*/false));
      EXPECT_EQ(0u, sample_info.frames_count);
    }

    // 6b. Nested transition (S1 switched to central for JS and resumed S2;
    // S2 suspends/returns to S1 so active_stack == S1 with parent == central
    // S0, while sp is still on detached S2).
    high_stack->jmpbuf()->parent = parent_stack;
    isolate->isolate_data()->set_active_stack(high_stack);
    {
      v8::RegisterState regs{};
      regs.pc = reinterpret_cast<void*>(pc);
      regs.sp = reinterpret_cast<void*>(detached_secondary_sp);
      regs.fp = reinterpret_cast<void*>(low_stack->base() - 64);

      EXPECT_FALSE(TickSample::GetStackSample(
          isolate, &regs, TickSample::kSkipCEntryFrame, frames.data(),
          frames.size(), &sample_info, nullptr,
          /*use_simulator_reg_state=*/false));
      EXPECT_EQ(0u, sample_info.frames_count);
    }
  }
}
#endif  // V8_ENABLE_WEBASSEMBLY

TEST_F(CpuProfilerTest, EntryFrameWithFastCCallCaller) {
  LocalContext env;
  Isolate* isolate = i_isolate();

  constexpr size_t kStackSize = 2048;
  alignas(Address) std::array<uint8_t, kStackSize> stack{};
  const Address stack_base = reinterpret_cast<Address>(stack.data());
  const Address sp = stack_base + 128;
  const Address entry_fp = stack_base + 512;
  const Address fast_call_fp = stack_base + 1024;
  const Address caller_fp = stack_base + 1536;
  const Address js_entry_sp = stack_base + kStackSize;
  const Address entry_pc =
      isolate->builtins()->code(Builtin::kJSEntry)->instruction_start();
  const Address fast_call_pc =
      isolate->builtins()->code(Builtin::kIllegal)->instruction_start();
  const Address caller_pc =
      isolate->builtins()->code(Builtin::kEmptyFunction)->instruction_start();
  const Address tagged_sentinel =
      ReadOnlyRoots(isolate).undefined_value().ptr();

  auto init_entry_frame = [&]() {
    stack.fill(0);
    base::Memory<Address>(entry_fp +
                          CommonFrameConstants::kContextOrFrameTypeOffset) =
        StackFrame::TypeToMarker(StackFrame::ENTRY);
  };

  auto init_js_frame = [&](Address fp, Address next_fp, Address next_pc) {
    base::Memory<Address>(
        fp + CommonFrameConstants::kContextOrFrameTypeOffset) = tagged_sentinel;
    base::Memory<Address>(fp + StandardFrameConstants::kFunctionOffset) =
        tagged_sentinel;
    base::Memory<Address>(fp + CommonFrameConstants::kCallerFPOffset) = next_fp;
    base::Memory<Address>(fp + CommonFrameConstants::kCallerPCOffset) = next_pc;
  };

  // Case 1: EntryFrame with valid saved fast C call caller FP/PC unwinds into
  // the outer fast C call frame (with InFastCCall() == true) and then into its
  // caller frame.
  {
    init_entry_frame();
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFrameFPOffset) =
        fast_call_fp;
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFramePCOffset) =
        fast_call_pc;
    init_js_frame(fast_call_fp, caller_fp, caller_pc);
    init_js_frame(caller_fp, kNullAddress, kNullAddress);

    StackFrameIteratorForProfilerForTesting it(isolate, entry_pc, entry_fp, sp,
                                               kNullAddress, js_entry_sp);
    CHECK(!it.done());
    CHECK_EQ(it.frame()->fp(), fast_call_fp);
    CHECK(it.frame()->InFastCCall());
    CHECK_EQ(it.frame()->unauthenticated_pc(), fast_call_pc);

    it.Advance();
    CHECK(!it.done());
    CHECK_EQ(it.frame()->fp(), caller_fp);
    CHECK(!it.frame()->InFastCCall());
    CHECK_EQ(it.frame()->unauthenticated_pc(), caller_pc);

    it.Advance();
    CHECK(it.done());
  }

  // Case 2: EntryFrame interrupted between pushing fast C call FP and PC
  // (null PC slot) terminates cleanly without hitting DCHECKs.
  {
    init_entry_frame();
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFrameFPOffset) =
        fast_call_fp;
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFramePCOffset) =
        kNullAddress;
    init_js_frame(fast_call_fp, kNullAddress, kNullAddress);

    StackFrameIteratorForProfilerForTesting it(isolate, entry_pc, entry_fp, sp,
                                               kNullAddress, js_entry_sp);
    CHECK(it.done());
  }

  // Case 3: EntryFrame with a backwards fast C call FP (<= entry_fp)
  // terminates cleanly.
  {
    init_entry_frame();
    const Address backwards_fp = entry_fp - 64;
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFrameFPOffset) =
        backwards_fp;
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFramePCOffset) =
        fast_call_pc;

    StackFrameIteratorForProfilerForTesting it(isolate, entry_pc, entry_fp, sp,
                                               kNullAddress, js_entry_sp);
    CHECK(it.done());
  }

  // Case 4: EntryFrame interrupted in JSEntry prologue before
  // kNextFastCallFrameFPOffset is pushed (slot lies below low_bound_).
  {
    init_entry_frame();
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFrameFPOffset) =
        fast_call_fp;
    base::Memory<Address>(entry_fp +
                          EntryFrameConstants::kNextFastCallFramePCOffset) =
        fast_call_pc;
    init_js_frame(fast_call_fp, kNullAddress, kNullAddress);
    const Address prologue_sp =
        entry_fp + StandardFrameConstants::kFunctionOffset;
    DCHECK_LT(entry_fp + EntryFrameConstants::kNextFastCallFrameFPOffset,
              prologue_sp);

    StackFrameIteratorForProfilerForTesting it(
        isolate, entry_pc, entry_fp, prologue_sp, kNullAddress, js_entry_sp);
    CHECK_EQ(it.top_frame_type(), StackFrame::ENTRY);
    CHECK(it.done());
  }
}

}  // namespace
}  // namespace cpu_profiler_unittest
}  // namespace internal
}  // namespace v8
