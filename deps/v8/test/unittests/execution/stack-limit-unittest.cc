// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

#include "include/v8-function.h"
#include "include/v8-script.h"
#include "src/api/api-inl.h"
#include "src/base/platform/platform.h"
#include "src/codegen/compiler.h"
#include "src/execution/isolate.h"
#include "src/objects/code.h"
#include "src/objects/js-function-inl.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"

#if defined(V8_OS_LINUX) && !defined(USE_SIMULATOR) &&                   \
    !defined(V8_USE_ADDRESS_SANITIZER) && !defined(ADDRESS_SANITIZER) && \
    !defined(MEMORY_SANITIZER) && !defined(THREAD_SANITIZER) &&          \
    !defined(UNDEFINED_SANITIZER)
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#define V8_TEST_LOW_STACK_UNDERFLOW 1
#endif

namespace v8::internal {

namespace {

class V8_NODISCARD ScopedStackLimit {
 public:
  explicit ScopedStackLimit(Isolate* isolate)
      : stack_guard_(isolate->stack_guard()),
        original_limit_(stack_guard_->real_climit()) {}
  ~ScopedStackLimit() { stack_guard_->SetStackLimit(original_limit_); }

  void SetLimit(uintptr_t limit) { stack_guard_->SetStackLimit(limit); }

 private:
  StackGuard* const stack_guard_;
  const uintptr_t original_limit_;
};

}  // namespace

using StackLimitTest = TestWithContext;

TEST_F(StackLimitTest, StackLimitCheckGapUnderflow) {
  Isolate* isolate = i_isolate();
  ScopedStackLimit stack_limit(isolate);
  StackLimitCheck check(isolate);

  const uintptr_t sp = GetCurrentStackPosition();
  constexpr uintptr_t kMaxPtr = std::numeric_limits<uintptr_t>::max();
  ASSERT_GT(sp, static_cast<uintptr_t>(64 * KB));
  const uintptr_t test_limit =
      std::max(isolate->stack_guard()->real_climit(), sp - 64 * KB);
  ASSERT_GT(sp, test_limit);
  stack_limit.SetLimit(test_limit);

  // Normal non-overflowing gaps.
  EXPECT_FALSE(check.JsHasOverflowed(0));
  if (sp - test_limit > static_cast<uintptr_t>(4 * KB)) {
    EXPECT_FALSE(check.JsHasOverflowed(1 * KB));
  }

  // Gap exceeding remaining stack without underflowing sp.
  if (sp - test_limit <= kMaxPtr - 64 * KB) {
    EXPECT_TRUE(check.JsHasOverflowed((sp - test_limit) + 64 * KB));
  }

  // Gaps >= sp must report overflow rather than wrapping unsigned subtraction.
  EXPECT_TRUE(check.JsHasOverflowed(sp));
  if (sp < kMaxPtr) {
    EXPECT_TRUE(check.JsHasOverflowed(sp + 1));
  }
  if (sp <= kMaxPtr - 64 * KB) {
    EXPECT_TRUE(check.JsHasOverflowed(sp + 64 * KB));
  }
  EXPECT_TRUE(check.JsHasOverflowed(kMaxPtr - 1024));
  EXPECT_TRUE(check.JsHasOverflowed(kMaxPtr));

  // Boundary case: real limit is zero.
  stack_limit.SetLimit(0);
  EXPECT_FALSE(check.JsHasOverflowed(0));
  EXPECT_FALSE(check.JsHasOverflowed(1 * KB));
  if (sp < kMaxPtr) {
    EXPECT_TRUE(check.JsHasOverflowed(sp + 1));
  }
  EXPECT_TRUE(check.JsHasOverflowed(kMaxPtr));

  // Boundary case: already-exhausted limit must report overflow for both zero
  // and wrapping gaps without overflowing limit + gap.
  const uintptr_t exhausted_limit =
      sp <= kMaxPtr - 64 * KB ? sp + 64 * KB : kMaxPtr;
  ASSERT_GT(exhausted_limit, sp);
  stack_limit.SetLimit(exhausted_limit);
  EXPECT_TRUE(check.JsHasOverflowed(0));
  EXPECT_TRUE(check.JsHasOverflowed(16 * KB));
  EXPECT_TRUE(check.JsHasOverflowed(sp));
  EXPECT_TRUE(check.JsHasOverflowed(kMaxPtr));

  stack_limit.SetLimit(kMaxPtr - 8);
  EXPECT_TRUE(check.JsHasOverflowed(0));
  EXPECT_TRUE(check.JsHasOverflowed(4 * KB));
  EXPECT_TRUE(check.JsHasOverflowed(kMaxPtr));
}

#ifdef USE_SIMULATOR
namespace {

V8_NOINLINE void RunBelowCLimit(StackGuard* stack_guard,
                                uintptr_t expected_real_jslimit,
                                uintptr_t secondary_limit, int depth) {
  volatile uintptr_t sp = GetCurrentStackPosition();
  if (sp >= stack_guard->real_climit()) {
    ASSERT_LT(depth, 1024);
    RunBelowCLimit(stack_guard, expected_real_jslimit, secondary_limit,
                   depth + 1);
    // Prevent tail-call optimization so C stack frames accumulate.
    sp = GetCurrentStackPosition();
    USE(sp);
    return;
  }

  ASSERT_EQ(stack_guard->jslimit(), expected_real_jslimit);

  {
    StackGuard::AdjustStackLimitForSimulatorScope outer_scope(stack_guard);
    EXPECT_NE(stack_guard->jslimit(), expected_real_jslimit);
    EXPECT_EQ(stack_guard->real_jslimit(), expected_real_jslimit);

    // Exiting a nested simulator scope must not clear the adjustment while
    // the enclosing scope is still active.
    {
      StackGuard::AdjustStackLimitForSimulatorScope inner_scope(stack_guard);
      EXPECT_NE(stack_guard->jslimit(), expected_real_jslimit);
    }
    EXPECT_NE(stack_guard->jslimit(), expected_real_jslimit);

    // Wasm stack switching while inside the adjusted scope must update
    // real_jslimit_ and leave jslimit_ at kInterruptLimit without tripping
    // the DCHECK.
    stack_guard->SetStackLimitForStackSwitching(secondary_limit);
    EXPECT_EQ(stack_guard->real_jslimit(), secondary_limit);
    EXPECT_NE(stack_guard->jslimit(), secondary_limit);

    stack_guard->SetStackLimitForStackSwitching(expected_real_jslimit);
    EXPECT_EQ(stack_guard->real_jslimit(), expected_real_jslimit);
  }

  // Exiting the outer scope without pending interrupts restores jslimit_.
  EXPECT_EQ(stack_guard->jslimit(), expected_real_jslimit);

  // A real interrupt requested inside the scope must remain active after exit.
  {
    StackGuard::AdjustStackLimitForSimulatorScope scope(stack_guard);
    stack_guard->RequestApiInterrupt();
  }
  EXPECT_NE(stack_guard->jslimit(), expected_real_jslimit);
  stack_guard->ClearApiInterrupt();
  EXPECT_EQ(stack_guard->jslimit(), expected_real_jslimit);
}

}  // namespace

TEST_F(StackLimitTest, AdjustStackLimitForSimulatorScope) {
  Isolate* isolate = i_isolate();
  ScopedStackLimit stack_limit(isolate);
  StackGuard* stack_guard = isolate->stack_guard();

  const uintptr_t sp = GetCurrentStackPosition();
  ASSERT_GT(sp, static_cast<uintptr_t>(4 * KB));
  const uintptr_t tight_climit =
      std::max(stack_guard->real_climit(), sp - 2 * KB);
  ASSERT_GT(sp, tight_climit);
  stack_limit.SetLimit(tight_climit);

  const uintptr_t original_jslimit = stack_guard->real_jslimit();
  const uintptr_t fake_secondary_limit = original_jslimit + 4 * KB;
  RunBelowCLimit(stack_guard, original_jslimit, fake_secondary_limit, 0);
}
#endif  // USE_SIMULATOR

#ifdef V8_TEST_LOW_STACK_UNDERFLOW

namespace {

std::string BuildNestedCallExpr(size_t target_regs, size_t max_args) {
  std::string zeros;
  zeros.reserve((max_args - 1) * 2);
  for (size_t i = 0; i < max_args - 1; ++i) {
    zeros += "0,";
  }
  const size_t levels = target_regs / max_args;
  const size_t rem = target_regs % max_args;
  std::string expr = "0";
  if (rem > 1) {
    expr = "h(";
    for (size_t i = 0; i < rem - 1; ++i) {
      expr += "0,";
    }
    expr += "0)";
  }
  for (size_t i = 0; i < levels; ++i) {
    expr = "h(" + zeros + expr + ")";
  }
  return expr;
}

struct LowStackThreadArgs {
  uintptr_t stack_bottom = 0;
  bool ignition_threw = false;
  bool sparkplug_expected = false;
  bool sparkplug_tested = false;
  bool sparkplug_threw = false;
  bool setup_ok = false;
  std::string failure_reason;
};

void RunLowStackUnderflowInIsolate(v8::Isolate* isolate,
                                   LowStackThreadArgs* args) {
  constexpr size_t kMaxArgs = Code::kMaxArguments - 1;
  constexpr uintptr_t kMaxArgsBytes =
      static_cast<uintptr_t>(kMaxArgs) * kSystemPointerSize;

  v8::Isolate::Scope isolate_scope(isolate);
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8::Context::New(isolate);
  v8::Context::Scope context_scope(context);

  // Choose frame_size F so that on entry:
  //   sp - F lands inside the PROT_NONE guard region below stack_bottom
  //     (so bypassing the prologue check faults even in non-DCHECK builds)
  //   sp < F + kSystemPointerSize * A  (sp - max_frame_size wraps past 0)
  const uintptr_t sp_now = GetCurrentStackPosition();
  const uintptr_t target_sp_after_fill = args->stack_bottom - 16 * KB;
  if (sp_now <= args->stack_bottom + 16 * KB ||
      target_sp_after_fill + 16 * KB >= kMaxArgsBytes) {
    args->failure_reason = "Unexpected stack pointer geometry";
    return;
  }
  const size_t target_frame_bytes = (sp_now - 8 * KB) - target_sp_after_fill;
  const size_t target_regs = target_frame_bytes / kSystemPointerSize;

  std::string source =
      "(function() {\n"
      "  function h() { return 0; }\n"
      "  return function f(run) {\n"
      "    if (run) { return " +
      BuildNestedCallExpr(target_regs, kMaxArgs) +
      "; }\n"
      "    return 42;\n"
      "  };\n"
      "})()";

  v8::Local<v8::String> v8_source =
      v8::String::NewFromUtf8(isolate, source.c_str()).ToLocalChecked();
  v8::Local<v8::Script> script =
      v8::Script::Compile(context, v8_source).ToLocalChecked();
  v8::Local<v8::Value> fn_val = script->Run(context).ToLocalChecked();
  v8::Local<v8::Function> fn = fn_val.As<v8::Function>();

  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  DirectHandle<JSFunction> js_func =
      Cast<JSFunction>(Utils::OpenDirectHandle(*fn));
  IsCompiledScope is_compiled_scope(
      js_func->shared()->is_compiled_scope(i_isolate));
  if (!js_func->is_compiled(i_isolate) &&
      !Compiler::Compile(i_isolate, js_func, Compiler::CLEAR_EXCEPTION,
                         &is_compiled_scope)) {
    args->failure_reason = "Failed to compile test function to bytecode";
    return;
  }

  Tagged<BytecodeArray> bytecode =
      js_func->shared()->GetBytecodeArray(i_isolate);
  const uintptr_t total_needed =
      static_cast<uintptr_t>(bytecode->frame_size()) +
      static_cast<uintptr_t>(bytecode->max_arguments()) * kSystemPointerSize;
  const uintptr_t sp_before_call = GetCurrentStackPosition();
  if (sp_before_call >= total_needed) {
    args->failure_reason = "Frame size did not exceed sp for underflow test";
    return;
  }
  args->setup_ok = true;

  v8::Local<v8::Value> false_val = v8::False(isolate);

  // 1. Ignition entry check (Generate_InterpreterEntryTrampoline).
  {
    v8::TryCatch try_catch(isolate);
    v8::MaybeLocal<v8::Value> result =
        fn->Call(context, v8::Undefined(isolate), 1, &false_val);
    args->ignition_threw = result.IsEmpty() && try_catch.HasCaught();
  }

  // 2. Sparkplug entry check (Generate_BaselineOutOfLinePrologue).
#ifdef V8_ENABLE_SPARKPLUG
  if (v8_flags.sparkplug && !v8_flags.jitless) {
    args->sparkplug_expected = true;
    JSFunction::EnsureFeedbackVector(i_isolate, js_func, &is_compiled_scope);
    if (Compiler::CompileBaseline(i_isolate, js_func, Compiler::CLEAR_EXCEPTION,
                                  &is_compiled_scope)) {
      args->sparkplug_tested = true;
      v8::TryCatch try_catch(isolate);
      v8::MaybeLocal<v8::Value> result =
          fn->Call(context, v8::Undefined(isolate), 1, &false_val);
      args->sparkplug_threw = result.IsEmpty() && try_catch.HasCaught();
    }
  }
#endif  // V8_ENABLE_SPARKPLUG
}

void* RunLowStackUnderflowThread(void* raw_arg) {
  auto* args = static_cast<LowStackThreadArgs*>(raw_arg);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> ab_allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = ab_allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  RunLowStackUnderflowInIsolate(isolate, args);
  isolate->Dispose();
  return nullptr;
}

}  // namespace

using StackLimitLowStackTest = ::v8::TestWithPlatform;

TEST_F(StackLimitLowStackTest, LowStackPrologueUnderflow) {
  constexpr size_t kMaxArgsBytes =
      static_cast<size_t>(Code::kMaxArguments - 1) * kSystemPointerSize;
  const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t guard_size = std::max<size_t>(page_size, 64 * KB);
  constexpr size_t kStackSize = 512 * KB;
  const size_t total_size = guard_size + kStackSize;

  // Map a low-address thread stack with a PROT_NONE guard region below it so
  // sp - (frame_size + ptr_size * max_args) underflows past zero while
  // sp - frame_size lands in the guard region.
  void* mapping = MAP_FAILED;
  uintptr_t stack_bottom = 0;
  for (uintptr_t hint :
       {uintptr_t{0x10000}, uintptr_t{0x20000}, uintptr_t{0x30000}}) {
    void* addr = mmap(reinterpret_cast<void*>(hint), total_size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (addr == MAP_FAILED) continue;
    uintptr_t candidate_bottom = reinterpret_cast<uintptr_t>(addr) + guard_size;
    if (candidate_bottom < kMaxArgsBytes) {
      mapping = addr;
      stack_bottom = candidate_bottom;
      break;
    }
    munmap(addr, total_size);
  }
  if (mapping == MAP_FAILED) {
    GTEST_SKIP() << "Could not map a low-address stack below " << kMaxArgsBytes;
  }

  ASSERT_EQ(0, mprotect(reinterpret_cast<void*>(stack_bottom), kStackSize,
                        PROT_READ | PROT_WRITE));

  FlagScope<int> stack_size_scope(&v8_flags.stack_size, 256);
  FlagScope<bool> no_always_sparkplug(&v8_flags.always_sparkplug, false);
  LowStackThreadArgs thread_args;
  thread_args.stack_bottom = stack_bottom;

  pthread_attr_t attr;
  ASSERT_EQ(0, pthread_attr_init(&attr));
  ASSERT_EQ(0, pthread_attr_setstack(
                   &attr, reinterpret_cast<void*>(stack_bottom), kStackSize));
  pthread_t thread;
  const int create_err =
      pthread_create(&thread, &attr, RunLowStackUnderflowThread, &thread_args);
  pthread_attr_destroy(&attr);
  ASSERT_EQ(0, create_err);
  ASSERT_EQ(0, pthread_join(thread, nullptr));

  ASSERT_EQ(0, munmap(mapping, total_size));

  ASSERT_TRUE(thread_args.setup_ok) << thread_args.failure_reason;
  EXPECT_TRUE(thread_args.ignition_threw);
  if (thread_args.sparkplug_expected) {
    EXPECT_TRUE(thread_args.sparkplug_tested);
    EXPECT_TRUE(thread_args.sparkplug_threw);
  }
}

#endif  // V8_TEST_LOW_STACK_UNDERFLOW

}  // namespace v8::internal
