// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "include/v8-function.h"
#include "src/codegen/assembler-inl.h"
#include "src/debug/debug-interface.h"
#include "src/execution/frames-inl.h"
#include "src/objects/property-descriptor.h"
#include "src/utils/utils.h"
#include "src/wasm/module-compiler.h"
#include "src/wasm/wasm-debug.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-module-builder.h"
#include "src/wasm/wasm-objects-inl.h"
#include "test/common/value-helper.h"
#include "test/common/wasm/test-signatures.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/unittests/wasm/wasm-runner.h"

namespace v8 {
namespace internal {
namespace wasm {

namespace {

debug::Location TranslateLocation(WasmRunnerBase* runner,
                                  const debug::Location& loc) {
  // Convert locations from {func_index, offset_in_func} to
  // {0, offset_in_module}.
  int func_index = loc.GetLineNumber();
  int func_offset = runner->builder().GetFunctionAt(func_index)->code.offset();
  int offset = loc.GetColumnNumber() + func_offset;
  return {0, offset};
}

void CheckLocations(
    WasmRunnerBase* runner, const NativeModule* native_module,
    debug::Location start, debug::Location end,
    std::initializer_list<debug::Location> expected_locations_init) {
  std::vector<debug::BreakLocation> locations;
  std::vector<debug::Location> expected_locations;
  for (auto loc : expected_locations_init) {
    expected_locations.push_back(TranslateLocation(runner, loc));
  }

  bool success = WasmScript::GetPossibleBreakpoints(
      native_module, TranslateLocation(runner, start),
      TranslateLocation(runner, end), &locations);
  CHECK(success);

  printf("got %d locations: ", static_cast<int>(locations.size()));
  for (size_t i = 0, e = locations.size(); i != e; ++i) {
    printf("%s<%d,%d>", i == 0 ? "" : ", ", locations[i].GetLineNumber(),
           locations[i].GetColumnNumber());
  }
  printf("\n");

  CHECK_EQ(expected_locations.size(), locations.size());
  for (size_t i = 0, e = locations.size(); i != e; ++i) {
    CHECK_EQ(expected_locations[i].GetLineNumber(),
             locations[i].GetLineNumber());
    CHECK_EQ(expected_locations[i].GetColumnNumber(),
             locations[i].GetColumnNumber());
  }
}

void CheckLocationsFail(WasmRunnerBase* runner,
                        const NativeModule* native_module,
                        debug::Location start, debug::Location end) {
  std::vector<debug::BreakLocation> locations;
  bool success = WasmScript::GetPossibleBreakpoints(
      native_module, TranslateLocation(runner, start),
      TranslateLocation(runner, end), &locations);
  CHECK(!success);
}

class BreakHandler : public debug::DebugDelegate {
 public:
  enum Action {
    Continue = StepAction::LastStepAction + 1,
    StepOver = StepAction::StepOver,
    StepInto = StepAction::StepInto,
    StepOut = StepAction::StepOut
  };
  struct BreakPoint {
    int position;
    Action action;
    std::function<void(void)> pre_action;
    BreakPoint(int position, Action action)
        : position(position), action(action), pre_action([]() {}) {}
    BreakPoint(int position, Action action,
               std::function<void(void)> pre_action)
        : position(position), action(action), pre_action(pre_action) {}
  };

  explicit BreakHandler(Isolate* isolate,
                        std::initializer_list<BreakPoint> expected_breaks)
      : isolate_(isolate), expected_breaks_(expected_breaks) {
    v8::debug::SetDebugDelegate(reinterpret_cast<v8::Isolate*>(isolate_), this);
  }
  ~BreakHandler() override {
    // Check that all expected breakpoints have been hit.
    CHECK_EQ(count_, expected_breaks_.size());
    v8::debug::SetDebugDelegate(reinterpret_cast<v8::Isolate*>(isolate_),
                                nullptr);
  }

  int count() const { return count_; }

 private:
  Isolate* isolate_;
  int count_ = 0;
  std::vector<BreakPoint> expected_breaks_;

  void BreakProgramRequested(v8::Local<v8::Context> paused_context,
                             const std::vector<int>&,
                             v8::debug::BreakReasons break_reasons) override {
    printf("Break #%d\n", count_);
    CHECK_GT(expected_breaks_.size(), count_);

    // Check the current position.
    DebuggableStackFrameIterator frame_it(isolate_);
    auto summ = FrameSummary::GetInnermost(frame_it.frame()).AsWasm();
    CHECK_EQ(expected_breaks_[count_].position, summ.code_offset());

    expected_breaks_[count_].pre_action();
    Action next_action = expected_breaks_[count_].action;
    switch (next_action) {
      case Continue:
        break;
      case StepOver:
      case StepInto:
      case StepOut:
        isolate_->debug()->PrepareStep(static_cast<StepAction>(next_action));
        break;
      default:
        UNREACHABLE();
    }
    ++count_;
  }
};

Handle<BreakPoint> SetBreakpoint(WasmRunnerBase* runner, int function_index,
                                 int byte_offset,
                                 int expected_set_byte_offset = -1) {
  runner->SwitchToDebug();
  int func_offset =
      runner->builder().GetFunctionAt(function_index)->code.offset();
  int code_offset = func_offset + byte_offset;
  if (expected_set_byte_offset == -1) expected_set_byte_offset = byte_offset;
  DirectHandle<WasmInstanceObject> instance =
      runner->builder().instance_object();
  DirectHandle<Script> script(instance->module_object()->script(),
                              runner->isolate());
  static int break_index = 0;
  Handle<BreakPoint> break_point = runner->isolate()->factory()->NewBreakPoint(
      break_index++, runner->isolate()->factory()->empty_string());
  CHECK(WasmScript::SetBreakPoint(script, &code_offset, break_point));
  return break_point;
}

void ClearBreakpoint(WasmRunnerBase* runner, int function_index,
                     int byte_offset, DirectHandle<BreakPoint> break_point) {
  int func_offset =
      runner->builder().GetFunctionAt(function_index)->code.offset();
  int code_offset = func_offset + byte_offset;
  DirectHandle<WasmInstanceObject> instance =
      runner->builder().instance_object();
  DirectHandle<Script> script(instance->module_object()->script(),
                              runner->isolate());
  CHECK(WasmScript::ClearBreakPoint(script, code_offset, break_point));
}

// Wrapper with operator<<.
struct WasmValWrapper {
  WasmValue val;

  bool operator==(const WasmValWrapper& other) const {
    return val == other.val;
  }

  [[maybe_unused]] friend std::ostream& operator<<(
      std::ostream& out, const WasmValWrapper& wrapper) {
    switch (wrapper.val.type().kind()) {
      case kI32:
        return out << "i32: " << wrapper.val.to<int32_t>();
      case kI64:
        return out << "i64: " << wrapper.val.to<int64_t>();
      case kF32:
        return out << "f32: " << wrapper.val.to<float>();
      case kF64:
        return out << "f64: " << wrapper.val.to<double>();
      default:
        UNIMPLEMENTED();
    }
  }
};

class CollectValuesBreakHandler : public debug::DebugDelegate {
 public:
  struct BreakpointValues {
    std::vector<WasmValue> locals;
    std::vector<WasmValue> stack;
  };

  explicit CollectValuesBreakHandler(
      Isolate* isolate, std::initializer_list<BreakpointValues> expected_values)
      : isolate_(isolate), expected_values_(expected_values) {
    v8::debug::SetDebugDelegate(reinterpret_cast<v8::Isolate*>(isolate_), this);
  }
  ~CollectValuesBreakHandler() override {
    v8::debug::SetDebugDelegate(reinterpret_cast<v8::Isolate*>(isolate_),
                                nullptr);
  }

 private:
  Isolate* isolate_;
  int count_ = 0;
  std::vector<BreakpointValues> expected_values_;

  void BreakProgramRequested(v8::Local<v8::Context> paused_context,
                             const std::vector<int>&,
                             v8::debug::BreakReasons break_reasons) override {
    printf("Break #%d\n", count_);
    CHECK_GT(expected_values_.size(), count_);
    auto& expected = expected_values_[count_];
    ++count_;

    HandleScope handles(isolate_);

    DebuggableStackFrameIterator frame_it(isolate_);
    WasmFrame* frame = WasmFrame::cast(frame_it.frame());
    DebugInfo* debug_info = frame->native_module()->GetDebugInfo();

    int num_locals = debug_info->GetNumLocals(frame->pc(), isolate_);
    CHECK_EQ(expected.locals.size(), num_locals);
    for (int i = 0; i < num_locals; ++i) {
      WasmValue local_value = debug_info->GetLocalValue(
          i, frame->pc(), frame->fp(), frame->callee_fp(), isolate_);
      CHECK_EQ(WasmValWrapper{expected.locals[i]}, WasmValWrapper{local_value});
    }

    int stack_depth = debug_info->GetStackDepth(frame->pc(), isolate_);
    CHECK_EQ(expected.stack.size(), stack_depth);
    for (int i = 0; i < stack_depth; ++i) {
      WasmValue stack_value = debug_info->GetStackValue(
          i, frame->pc(), frame->fp(), frame->callee_fp(), isolate_);
      CHECK_EQ(WasmValWrapper{expected.stack[i]}, WasmValWrapper{stack_value});
    }

    isolate_->debug()->PrepareStep(StepAction::StepInto);
  }
};

// Special template to explicitly cast to WasmValue.
template <typename Arg>
WasmValue MakeWasmVal(Arg arg) {
  return WasmValue(arg);
}
// Translate long to i64 (ambiguous otherwise).
template <>
WasmValue MakeWasmVal(long arg) {  // NOLINT: allow long parameter
  return WasmValue(static_cast<int64_t>(arg));
}

template <typename... Args>
std::vector<WasmValue> wasmVec(Args... args) {
  std::array<WasmValue, sizeof...(args)> arr{{MakeWasmVal(args)...}};
  return std::vector<WasmValue>{arr.begin(), arr.end()};
}

int GetIntReturnValue(MaybeDirectHandle<Object> retval) {
  CHECK(!retval.is_null());
  int result;
  CHECK(Object::ToInt32(*retval.ToHandleChecked(), &result));
  return result;
}

}  // namespace

using WasmBreakpointsTest = WasmExecutionTestBase;
#define WASM_EXEC_TEST_SUITE WasmBreakpointsTest

WASM_COMPILED_EXEC_TEST(WasmCollectPossibleBreakpoints) {
  WasmRunner<int> runner(execution_tier);

  runner.Build({WASM_NOP, WASM_I32_ADD(WASM_ZERO, WASM_ONE)});

  Tagged<WasmInstanceObject> instance = *runner.builder().instance_object();
  CppGCManaged<NativeModule>::Ptr native_module =
      instance->module_object()->native_module();

  // Check all locations for function 0.
  CheckLocations(&runner, native_module.raw(), {0, 0}, {0, 10},
                 {{0, 1}, {0, 2}, {0, 4}, {0, 6}, {0, 7}});
  // Check a range ending at an instruction.
  CheckLocations(&runner, native_module.raw(), {0, 2}, {0, 4}, {{0, 2}});
  // Check a range ending one behind an instruction.
  CheckLocations(&runner, native_module.raw(), {0, 2}, {0, 5},
                 {{0, 2}, {0, 4}});
  // Check a range starting at an instruction.
  CheckLocations(&runner, native_module.raw(), {0, 7}, {0, 8}, {{0, 7}});
  // Check from an instruction to beginning of next function.
  CheckLocations(&runner, native_module.raw(), {0, 7}, {0, 10}, {{0, 7}});
  // Check from end of one function (no valid instruction position) to beginning
  // of next function. Must be empty, but not fail.
  CheckLocations(&runner, native_module.raw(), {0, 8}, {0, 10}, {});
  // Check from one after the end of the function. Must fail.
  CheckLocationsFail(&runner, native_module.raw(), {0, 9}, {0, 10});
}

WASM_COMPILED_EXEC_TEST(WasmSimpleBreak) {
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  runner.Build({WASM_NOP, WASM_I32_ADD(WASM_I32V_1(11), WASM_I32V_1(3))});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());
  SetBreakpoint(&runner, runner.function_index(), 4, 4);

  BreakHandler count_breaks(isolate, {{4, BreakHandler::Continue}});

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(WasmNonBreakablePosition) {
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  runner.Build({WASM_RETURN(WASM_I32V_2(1024))});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());
  SetBreakpoint(&runner, runner.function_index(), 2, 4);

  BreakHandler count_breaks(isolate, {{4, BreakHandler::Continue}});

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(1024, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(WasmSimpleStepping) {
  WasmRunner<int> runner(execution_tier);
  runner.Build({WASM_I32_ADD(WASM_I32V_1(11), WASM_I32V_1(3))});

  Isolate* isolate = runner.isolate();
  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  // Set breakpoint at the first I32Const.
  SetBreakpoint(&runner, runner.function_index(), 1, 1);

  BreakHandler count_breaks(isolate,
                            {
                                {1, BreakHandler::StepOver},  // I32Const
                                {3, BreakHandler::StepOver},  // I32Const
                                {5, BreakHandler::Continue}   // I32Add
                            });

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(WasmStepInAndOut) {
  WasmRunner<int, int> runner(execution_tier);
  runner.SwitchToDebug();
  WasmFunctionCompiler& f2 = runner.NewFunction<void>();
  f2.AllocateLocal(kWasmI32);

  // Call f2 via indirect call, because a direct call requires f2 to exist when
  // we compile main, but we need to compile main first so that the order of
  // functions in the code section matches the function indexes.

  // return arg0
  runner.Build({WASM_RETURN(WASM_LOCAL_GET(0))});
  // for (int i = 0; i < 10; ++i) { f2(i); }
  f2.Build({WASM_LOOP(
      WASM_BR_IF(0,
                 WASM_BINOP(kExprI32GeU, WASM_LOCAL_GET(0), WASM_I32V_1(10))),
      WASM_LOCAL_SET(0, WASM_BINOP(kExprI32Sub, WASM_LOCAL_GET(0), WASM_ONE)),
      WASM_CALL_FUNCTION(runner.function_index(), WASM_LOCAL_GET(0)), WASM_DROP,
      WASM_BR(1))});

  Isolate* isolate = runner.isolate();
  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(f2.function_index());

  // Set first breakpoint on the LocalGet (offset 19) before the Call.
  SetBreakpoint(&runner, f2.function_index(), 19, 19);

  BreakHandler count_breaks(isolate,
                            {
                                {19, BreakHandler::StepInto},  // LocalGet
                                {21, BreakHandler::StepInto},  // Call
                                {1, BreakHandler::StepOut},    // in f2
                                {23, BreakHandler::Continue}   // After Call
                            });

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  CHECK(!Execution::Call(isolate, main_fun_wrapper, global, {}).is_null());
}

WASM_COMPILED_EXEC_TEST(WasmGetLocalsAndStack) {
  WasmRunner<void, int> runner(execution_tier);
  runner.AllocateLocal(kWasmI64);
  runner.AllocateLocal(kWasmF32);
  runner.AllocateLocal(kWasmF64);

  runner.Build(
      {// set [1] to 17
       WASM_LOCAL_SET(1, WASM_I64V_1(17)),
       // set [2] to <arg0> = 7
       WASM_LOCAL_SET(2, WASM_F32_SCONVERT_I32(WASM_LOCAL_GET(0))),
       // set [3] to <arg1>/2 = 8.5
       WASM_LOCAL_SET(3, WASM_F64_DIV(WASM_F64_SCONVERT_I64(WASM_LOCAL_GET(1)),
                                      WASM_F64(2)))});

  Isolate* isolate = runner.isolate();
  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  // Set breakpoint at the first instruction (7 bytes for local decls: num
  // entries + 3x<count, type>).
  SetBreakpoint(&runner, runner.function_index(), 7, 7);

  CollectValuesBreakHandler break_handler(
      isolate,
      {
          // params + locals          stack
          {wasmVec(7, 0L, 0.f, 0.), wasmVec()},          // 0: i64.const[17]
          {wasmVec(7, 0L, 0.f, 0.), wasmVec(17L)},       // 1: set_local[1]
          {wasmVec(7, 17L, 0.f, 0.), wasmVec()},         // 2: get_local[0]
          {wasmVec(7, 17L, 0.f, 0.), wasmVec(7)},        // 3: f32.convert_s
          {wasmVec(7, 17L, 0.f, 0.), wasmVec(7.f)},      // 4: set_local[2]
          {wasmVec(7, 17L, 7.f, 0.), wasmVec()},         // 5: get_local[1]
          {wasmVec(7, 17L, 7.f, 0.), wasmVec(17L)},      // 6: f64.convert_s
          {wasmVec(7, 17L, 7.f, 0.), wasmVec(17.)},      // 7: f64.const[2]
          {wasmVec(7, 17L, 7.f, 0.), wasmVec(17., 2.)},  // 8: f64.div
          {wasmVec(7, 17L, 7.f, 0.), wasmVec(8.5)},      // 9: set_local[3]
          {wasmVec(7, 17L, 7.f, 8.5), wasmVec()},        // 10: end
      });

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  DirectHandle<Object> args[]{direct_handle(Smi::FromInt(7), isolate)};
  CHECK(
      !Execution::Call(isolate, main_fun_wrapper, global, base::VectorOf(args))
           .is_null());
}

WASM_COMPILED_EXEC_TEST(WasmRemoveBreakPoint) {
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  runner.Build(
      {WASM_NOP, WASM_NOP, WASM_NOP, WASM_NOP, WASM_NOP, WASM_I32V_1(14)});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  SetBreakpoint(&runner, runner.function_index(), 1, 1);
  SetBreakpoint(&runner, runner.function_index(), 2, 2);
  Handle<BreakPoint> to_delete =
      SetBreakpoint(&runner, runner.function_index(), 3, 3);
  SetBreakpoint(&runner, runner.function_index(), 4, 4);

  BreakHandler count_breaks(isolate, {{1, BreakHandler::Continue},
                                      {2, BreakHandler::Continue,
                                       [&runner, &to_delete]() {
                                         ClearBreakpoint(
                                             &runner, runner.function_index(),
                                             3, to_delete);
                                       }},
                                      {4, BreakHandler::Continue}});

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(WasmRemoveLastBreakPoint) {
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  runner.Build(
      {WASM_NOP, WASM_NOP, WASM_NOP, WASM_NOP, WASM_NOP, WASM_I32V_1(14)});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  SetBreakpoint(&runner, runner.function_index(), 1, 1);
  SetBreakpoint(&runner, runner.function_index(), 2, 2);
  Handle<BreakPoint> to_delete =
      SetBreakpoint(&runner, runner.function_index(), 3, 3);

  BreakHandler count_breaks(
      isolate, {{1, BreakHandler::Continue},
                {2, BreakHandler::Continue, [&runner, &to_delete]() {
                   ClearBreakpoint(&runner, runner.function_index(), 3,
                                   to_delete);
                 }}});

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(WasmRemoveAllBreakPoint) {
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  runner.Build(
      {WASM_NOP, WASM_NOP, WASM_NOP, WASM_NOP, WASM_NOP, WASM_I32V_1(14)});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  Handle<BreakPoint> bp1 =
      SetBreakpoint(&runner, runner.function_index(), 1, 1);
  Handle<BreakPoint> bp2 =
      SetBreakpoint(&runner, runner.function_index(), 2, 2);
  Handle<BreakPoint> bp3 =
      SetBreakpoint(&runner, runner.function_index(), 3, 3);

  BreakHandler count_breaks(
      isolate, {{1, BreakHandler::Continue, [&runner, &bp1, &bp2, &bp3]() {
                   ClearBreakpoint(&runner, runner.function_index(), 1, bp1);
                   ClearBreakpoint(&runner, runner.function_index(), 3, bp3);
                   ClearBreakpoint(&runner, runner.function_index(), 2, bp2);
                 }}});

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(WasmBreakInPostMVP) {
  // This test checks that we don't fail if experimental / post-MVP opcodes are
  // being used. There was a bug where we were trying to update the "detected"
  // features set, but we were passing a nullptr when compiling with
  // breakpoints.
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  // [] -> [i32, i32]
  ValueType sig_types[] = {kWasmI32, kWasmI32};
  FunctionSig sig{2, 0, sig_types};
  ModuleTypeIndex sig_idx = runner.builder().AddSignature(&sig);

  constexpr int kReturn = 13;
  constexpr int kIgnored = 23;
  runner.Build(
      {WASM_BLOCK_X(sig_idx, WASM_I32V_1(kReturn), WASM_I32V_1(kIgnored)),
       WASM_DROP});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  SetBreakpoint(&runner, runner.function_index(), 3, 3);

  BreakHandler count_breaks(isolate, {{3, BreakHandler::Continue}});

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(kReturn, GetIntReturnValue(retval));
}

WASM_COMPILED_EXEC_TEST(Regress10889) {
  FLAG_SCOPE(print_wasm_code);
  WasmRunner<int> runner(execution_tier);
  runner.Build({WASM_I32V_1(0)});
  SetBreakpoint(&runner, runner.function_index(), 1, 1);
}

WASM_COMPILED_EXEC_TEST(WasmBreakpointMultipleScripts) {
  WasmRunner<int> runner(execution_tier);
  Isolate* isolate = runner.isolate();

  runner.Build({WASM_NOP, WASM_I32_ADD(WASM_I32V_1(11), WASM_I32V_1(3))});
  runner.SwitchToDebug();

  DirectHandle<WasmInstanceObject> instance =
      runner.builder().instance_object();
  DirectHandle<WasmModuleObject> module_object(instance->module_object(),
                                               isolate);
  DirectHandle<Script> script1(module_object->script(), isolate);
  std::shared_ptr<NativeModule> native_module =
      module_object->managed_native_module()->get();
  DirectHandle<Script> script2 = GetWasmEngine()->GetOrCreateScript(
      isolate, native_module, "custom://other-url.wasm");
  CHECK_NE(*script1, *script2);

  int func_offset =
      runner.builder().GetFunctionAt(runner.function_index())->code.offset();
  int code_offset = func_offset + 1;

  DirectHandle<BreakPoint> bp1 =
      isolate->factory()->NewBreakPoint(1, isolate->factory()->empty_string());
  DirectHandle<BreakPoint> bp2 =
      isolate->factory()->NewBreakPoint(2, isolate->factory()->empty_string());
  DirectHandle<BreakPoint> bp3 =
      isolate->factory()->NewBreakPoint(3, isolate->factory()->empty_string());

  // Set two breakpoints at the same offset on script1, and one on script2.
  CHECK(WasmScript::SetBreakPoint(script1, &code_offset, bp1));
  CHECK(WasmScript::SetBreakPoint(script1, &code_offset, bp2));
  CHECK(WasmScript::SetBreakPoint(script2, &code_offset, bp3));

  // Clearing bp1 (on script1) and bp3 (on script2) must leave bp2 active on
  // script1.
  CHECK(WasmScript::ClearBreakPoint(script1, code_offset, bp1));
  CHECK(WasmScript::ClearBreakPoint(script2, code_offset, bp3));

  BreakHandler count_breaks(isolate, {{1, BreakHandler::Continue}});

  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());
  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));

  // Clearing the last remaining breakpoint (bp2 on script1) must remove it
  // from DebugInfo, and clearing again must return false.
  CHECK(WasmScript::ClearBreakPoint(script1, code_offset, bp2));
  CHECK(!WasmScript::ClearBreakPoint(script1, code_offset, bp2));
  retval = Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
}

namespace {
class SkipListBreakHandler : public debug::DebugDelegate {
 public:
  explicit SkipListBreakHandler(Isolate* isolate, int skipped_offset,
                                std::vector<int>* hit_offsets,
                                std::vector<int>* hit_breakpoint_ids,
                                bool schedule_break_on_first = false)
      : isolate_(isolate),
        skipped_offset_(skipped_offset),
        hit_offsets_(hit_offsets),
        hit_breakpoint_ids_(hit_breakpoint_ids),
        schedule_break_on_first_(schedule_break_on_first) {
    v8::debug::SetDebugDelegate(reinterpret_cast<v8::Isolate*>(isolate_), this);
  }
  ~SkipListBreakHandler() override {
    v8::debug::SetDebugDelegate(reinterpret_cast<v8::Isolate*>(isolate_),
                                nullptr);
  }

  bool ShouldBeSkipped(v8::Local<v8::debug::Script> script, int line,
                       int column) override {
    return line == 0 && column == skipped_offset_;
  }

  void BreakProgramRequested(v8::Local<v8::Context> paused_context,
                             const std::vector<int>& inspector_break_points_hit,
                             v8::debug::BreakReasons break_reasons) override {
    DebuggableStackFrameIterator frame_it(isolate_);
    auto summ = FrameSummary::GetInnermost(frame_it.frame()).AsWasm();
    hit_offsets_->push_back(summ.code_offset());
    for (int id : inspector_break_points_hit) {
      hit_breakpoint_ids_->push_back(id);
    }
    if (hit_offsets_->size() == 1) {
      if (schedule_break_on_first_) {
        isolate_->debug()->SetBreakOnNextFunctionCall();
      }
      isolate_->debug()->PrepareStep(StepAction::StepOver);
    }
  }

 private:
  Isolate* isolate_;
  int skipped_offset_;
  std::vector<int>* hit_offsets_;
  std::vector<int>* hit_breakpoint_ids_;
  bool schedule_break_on_first_;
};

// Helper for tests that tier up a Wasm callee to TurboFan mid-execution and
// schedule a deferred BreakRightNow interrupt inside a loop stack check.
struct OptWasmDeferredBreakHelper {
  OptWasmDeferredBreakHelper(Isolate* iso, v8::Isolate* v8_iso,
                             v8::debug::BreakReason reason)
      : isolate(iso), v8_isolate(v8_iso), break_reason(reason) {}

  Isolate* isolate;
  v8::Isolate* v8_isolate;
  v8::debug::BreakReason break_reason;
  Handle<WasmInstanceObject> instance{};
  uint32_t opt_wasm_index = 0;

  static OptWasmDeferredBreakHelper* FromInfo(
      const v8::FunctionCallbackInfo<v8::Value>& info) {
    return static_cast<OptWasmDeferredBreakHelper*>(
        info.Data().As<v8::External>()->Value(
            v8::kExternalPointerTypeTagDefault));
  }

  static void SetupOpt(const v8::FunctionCallbackInfo<v8::Value>& info) {
    auto* self = FromInfo(info);
    v8::debug::LeaveDebuggingForIsolate(self->v8_isolate);
    DirectHandle<WasmTrustedInstanceData> trusted_data(
        self->instance->trusted_data(self->isolate), self->isolate);
    TierUpNowForTesting(self->isolate, *trusted_data, self->opt_wasm_index);
    WasmCodeRefScope code_ref_scope;
    WasmCode* opt_code =
        trusted_data->native_module()->GetCode(self->opt_wasm_index);
    CHECK(opt_code != nullptr && !opt_code->is_liftoff());
  }

  static void TriggerBreak(const v8::FunctionCallbackInfo<v8::Value>& info) {
    auto* self = FromInfo(info);
    v8::debug::EnterDebuggingForIsolate(self->v8_isolate);
    self->v8_isolate->RequestInterrupt(
        [](v8::Isolate* v8_iso, void* data) {
          auto reason = static_cast<v8::debug::BreakReason>(
              reinterpret_cast<uintptr_t>(data));
          v8::debug::BreakRightNow(v8_iso, v8::debug::BreakReasons({reason}));
        },
        reinterpret_cast<void*>(static_cast<uintptr_t>(self->break_reason)));
    info.GetReturnValue().Set(5);
  }

  DirectHandle<JSObject> NewEnv() {
    DirectHandle<JSObject> env =
        isolate->factory()->NewJSObject(isolate->object_function());
    AddCallback(env, "setup_opt", &SetupOpt);
    AddCallback(env, "trigger_break", &TriggerBreak);
    return env;
  }

  void AddCallback(DirectHandle<JSObject> env, const char* name,
                   v8::FunctionCallback cb) {
    v8::Local<v8::Context> ctx = v8_isolate->GetCurrentContext();
    v8::Local<v8::Function> fn =
        v8::FunctionTemplate::New(
            v8_isolate, cb,
            v8::External::New(v8_isolate, this,
                              v8::kExternalPointerTypeTagDefault))
            ->GetFunction(ctx)
            .ToLocalChecked();
    AddProperty(env, name, v8::Utils::OpenDirectHandle(*fn));
  }

  void AddProperty(DirectHandle<JSObject> obj, const char* name,
                   DirectHandle<Object> val) {
    JSObject::AddProperty(isolate, obj,
                          isolate->factory()->InternalizeUtf8String(name), val,
                          NONE);
  }

  uint32_t AddOptLoopFunction(WasmModuleBuilder* builder, uint32_t num_imports,
                              uint32_t trigger_idx,
                              std::optional<uint32_t> callee_idx = {}) {
    TestSignatures sigs;
    WasmFunctionBuilder* opt_wasm = builder->AddFunction(sigs.v_v());
    opt_wasm_index = num_imports + opt_wasm->func_index();
    uint32_t loop_var = opt_wasm->AddLocal(kWasmI32);
    opt_wasm->EmitCode({
        WASM_LOCAL_SET(loop_var, WASM_CALL_FUNCTION0(trigger_idx)),
        WASM_LOOP(WASM_BR_IF(
            0, WASM_LOCAL_TEE(loop_var, WASM_I32_SUB(WASM_LOCAL_GET(loop_var),
                                                     WASM_ONE)))),
    });
    if (callee_idx.has_value()) {
      opt_wasm->EmitCode({WASM_CALL_FUNCTION0(*callee_idx)});
    }
    opt_wasm->EmitCode({kExprEnd});
    return opt_wasm_index;
  }

  MaybeDirectHandle<Object> CompileInstantiateAndCall(
      WasmModuleBuilder* builder, DirectHandle<JSObject> env) {
    ZoneBuffer buffer(builder->zone());
    builder->WriteTo(&buffer);
    ErrorThrower thrower(isolate, "OptWasmDeferredBreakHelper");
    DirectHandle<WasmModuleObject> module_object =
        GetWasmEngine()
            ->SyncCompile(isolate, WasmEnabledFeatures::FromIsolate(isolate),
                          CompileTimeImports{}, &thrower,
                          base::UniqueCopyOf(base::VectorOf(buffer)))
            .ToHandleChecked();
    CHECK(!thrower.error());
    DirectHandle<JSObject> ffi =
        isolate->factory()->NewJSObject(isolate->object_function());
    AddProperty(ffi, "env", env);
    instance = indirect_handle(
        GetWasmEngine()
            ->SyncInstantiate(isolate, &thrower, module_object, ffi)
            .ToHandleChecked(),
        isolate);
    CHECK(!thrower.error());
    DirectHandle<JSObject> exports(instance->exports_object(), isolate);
    DirectHandle<JSFunction> caller_fn =
        Cast<JSFunction>(JSObject::GetProperty(isolate, exports, "caller_wasm")
                             .ToHandleChecked());
    DirectHandle<Object> global(isolate->context()->global_object(), isolate);
    return Execution::Call(isolate, caller_fn, global, {});
  }
};
}  // namespace

WASM_COMPILED_EXEC_TEST(WasmSteppingWithSkipListHitsBreakpoint) {
  WasmRunner<int> runner(execution_tier);
  runner.Build({WASM_I32_ADD(WASM_I32V_1(11), WASM_I32V_1(3))});

  Isolate* isolate = runner.isolate();
  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());

  // Set breakpoint at the first I32Const (offset 1) and second I32Const
  // (offset 3).
  Handle<BreakPoint> bp1 =
      SetBreakpoint(&runner, runner.function_index(), 1, 1);
  Handle<BreakPoint> bp2 =
      SetBreakpoint(&runner, runner.function_index(), 3, 3);

  int func_offset =
      runner.builder().GetFunctionAt(runner.function_index())->code.offset();
  int skipped_module_offset = func_offset + 3;

  std::vector<int> hit_offsets;
  std::vector<int> hit_breakpoint_ids;
  SkipListBreakHandler handler(isolate, skipped_module_offset, &hit_offsets,
                               &hit_breakpoint_ids);

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));

  // Stepping from offset 1 with offset 3 in the skip list must still pause at
  // the user breakpoint at offset 3 and report both breakpoints as hit.
  std::vector<int> expected_offsets = {1, 3};
  std::vector<int> expected_bp_ids = {bp1->id(), bp2->id()};
  CHECK_EQ(expected_offsets, hit_offsets);
  CHECK_EQ(expected_bp_ids, hit_breakpoint_ids);
}

WASM_COMPILED_EXEC_TEST(WasmSteppingWithSkipListHitsScheduledBreak) {
  WasmRunner<int> runner(execution_tier);
  runner.Build({WASM_I32_ADD(WASM_I32V_1(11), WASM_I32V_1(3))});

  Isolate* isolate = runner.isolate();
  DirectHandle<JSFunction> main_fun_wrapper =
      runner.builder().WrapCode(runner.function_index());
  SetBreakpoint(&runner, runner.function_index(), 1, 1);

  int func_offset =
      runner.builder().GetFunctionAt(runner.function_index())->code.offset();
  std::vector<int> hit_offsets;
  std::vector<int> hit_bp_ids;
  SkipListBreakHandler handler(isolate, func_offset + 3, &hit_offsets,
                               &hit_bp_ids, /*schedule_break_on_first=*/true);

  DirectHandle<Object> global(isolate->context()->global_object(), isolate);
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate, main_fun_wrapper, global, {});
  CHECK_EQ(14, GetIntReturnValue(retval));
  CHECK_EQ(std::vector<int>({1, 3}), hit_offsets);
}

TEST_F(WasmBreakpointsTest, DeferredBreakClearsWasmSteppingFrame) {
  Isolate* isolate = InitIsolateOnce();
  v8::Isolate* v8_isolate = reinterpret_cast<v8::Isolate*>(isolate);
  v8::HandleScope v8_scope(v8_isolate);
  HandleScope scope(isolate);

  Zone zone(isolate->allocator(), ZONE_NAME);
  WasmModuleBuilder builder(&zone);
  TestSignatures sigs;
  uint32_t setup_opt_idx = builder.AddImport("setup_opt", sigs.v_v(), "env");
  uint32_t trigger_idx = builder.AddImport("trigger_break", sigs.i_v(), "env");
  uint32_t callee1_idx = builder.AddImport("callee1", sigs.v_v(), "env");
  uint32_t callee2_idx = builder.AddImport("callee2", sigs.v_v(), "env");

  OptWasmDeferredBreakHelper helper{isolate, v8_isolate,
                                    v8::debug::BreakReason::kScheduled};
  uint32_t opt_idx =
      helper.AddOptLoopFunction(&builder, 4, trigger_idx, callee1_idx);

  WasmFunctionBuilder* caller_wasm = builder.AddFunction(sigs.i_v());
  uint32_t caller_wasm_index = 4 + caller_wasm->func_index();
  caller_wasm->EmitCode({WASM_CALL_FUNCTION0(setup_opt_idx),
                         WASM_CALL_FUNCTION0(opt_idx), WASM_NOP,
                         WASM_CALL_FUNCTION0(callee2_idx)});
  int bp_code_offset = static_cast<int>(1 + caller_wasm->GetPosition());
  caller_wasm->EmitCode({WASM_NOP, WASM_I32V_1(42), kExprEnd});
  builder.AddExport("caller_wasm", caller_wasm);

  DirectHandle<JSObject> env = helper.NewEnv();
  helper.AddProperty(env, "callee1",
                     v8::Utils::OpenDirectHandle(
                         *CompileRun("(function callee1() { return 1; })")));
  helper.AddProperty(env, "callee2",
                     v8::Utils::OpenDirectHandle(
                         *CompileRun("(function callee2() { debugger; })")));

  struct Delegate : public debug::DebugDelegate {
    OptWasmDeferredBreakHelper* helper;
    uint32_t caller_idx;
    int bp_code_offset;
    int breaks = 0;
    bool hit_wasm_bp = false;
    Delegate(OptWasmDeferredBreakHelper* h, uint32_t idx, int offset)
        : helper(h), caller_idx(idx), bp_code_offset(offset) {}

    void BreakProgramRequested(v8::Local<v8::Context>, const std::vector<int>&,
                               v8::debug::BreakReasons reasons) override {
      HandleScope inner(helper->isolate);
      DebuggableStackFrameIterator it(helper->isolate);
      CHECK(!it.done());
      if (breaks == 0) {
        CHECK(it.frame()->is_javascript());
        CHECK(reasons.contains(v8::debug::BreakReason::kScheduled));
      } else if (breaks == 1) {
        CHECK(it.frame()->is_javascript());
        CHECK(reasons.contains(v8::debug::BreakReason::kDebuggerStatement));
        DirectHandle<Script> script(helper->instance->module_object()->script(),
                                    helper->isolate);
        int func_offset = helper->instance->module_object()
                              ->native_module()
                              ->module()
                              ->functions[caller_idx]
                              .code.offset();
        int pos = func_offset + bp_code_offset;
        DirectHandle<BreakPoint> bp = helper->isolate->factory()->NewBreakPoint(
            1, helper->isolate->factory()->empty_string());
        CHECK(WasmScript::SetBreakPoint(script, &pos, bp));
      } else if (breaks == 2) {
        CHECK(it.frame()->is_wasm());
        CHECK_EQ(bp_code_offset,
                 FrameSummary::GetInnermost(it.frame()).AsWasm().code_offset());
        hit_wasm_bp = true;
      }
      ++breaks;
    }
  } delegate(&helper, caller_wasm_index, bp_code_offset);

  v8::debug::SetDebugDelegate(v8_isolate, &delegate);
  v8::debug::EnterDebuggingForIsolate(v8_isolate);
  MaybeDirectHandle<Object> retval =
      helper.CompileInstantiateAndCall(&builder, env);
  v8::debug::SetDebugDelegate(v8_isolate, nullptr);
  v8::debug::LeaveDebuggingForIsolate(v8_isolate);

  CHECK_EQ(42, GetIntReturnValue(retval));
  CHECK_EQ(3, delegate.breaks);
  EXPECT_TRUE(delegate.hit_wasm_bp);
}

TEST_F(WasmBreakpointsTest, WasmOomBreakOverridesBlackboxing) {
  Isolate* isolate = InitIsolateOnce();
  v8::Isolate* v8_isolate = reinterpret_cast<v8::Isolate*>(isolate);
  v8::HandleScope v8_scope(v8_isolate);
  HandleScope scope(isolate);

  Zone zone(isolate->allocator(), ZONE_NAME);
  WasmModuleBuilder builder(&zone);
  TestSignatures sigs;
  uint32_t setup_opt_idx = builder.AddImport("setup_opt", sigs.v_v(), "env");
  uint32_t trigger_idx = builder.AddImport("trigger_break", sigs.i_v(), "env");

  OptWasmDeferredBreakHelper helper{isolate, v8_isolate,
                                    v8::debug::BreakReason::kOOM};
  uint32_t opt_idx = helper.AddOptLoopFunction(&builder, 2, trigger_idx);
  WasmFunctionBuilder* caller_wasm = builder.AddFunction(sigs.i_v());
  caller_wasm->EmitCode({WASM_CALL_FUNCTION0(setup_opt_idx),
                         WASM_CALL_FUNCTION0(opt_idx), WASM_I32V_1(42),
                         kExprEnd});
  builder.AddExport("caller_wasm", caller_wasm);

  struct Delegate : public debug::DebugDelegate {
    bool hit_oom = false;
    bool IsFunctionBlackboxed(v8::Local<debug::Script>, const debug::Location&,
                              const debug::Location&) override {
      return true;
    }
    void BreakProgramRequested(v8::Local<v8::Context>, const std::vector<int>&,
                               v8::debug::BreakReasons reasons) override {
      hit_oom |= reasons.contains(v8::debug::BreakReason::kOOM);
    }
  } delegate;

  v8::debug::SetDebugDelegate(v8_isolate, &delegate);
  v8::debug::EnterDebuggingForIsolate(v8_isolate);
  MaybeDirectHandle<Object> retval =
      helper.CompileInstantiateAndCall(&builder, helper.NewEnv());
  v8::debug::SetDebugDelegate(v8_isolate, nullptr);
  v8::debug::LeaveDebuggingForIsolate(v8_isolate);

  CHECK_EQ(42, GetIntReturnValue(retval));
  EXPECT_TRUE(delegate.hit_oom);
}

TEST_F(WasmBreakpointsTest, WasmDebugBreaksIgnoredWhenBreakDisabledOrRestart) {
  WasmRunner<void> runner(TestExecutionTier::kLiftoff);
  runner.Build({WASM_NOP});
  SetBreakpoint(&runner, runner.function_index(), 1, 1);

  Isolate* isolate = runner.isolate();
  v8::Isolate* v8_isolate = reinterpret_cast<v8::Isolate*>(isolate);
  DirectHandle<JSFunction> nop_fn =
      runner.builder().WrapCode(runner.function_index());

  struct State {
    Isolate* isolate;
    DirectHandle<JSFunction> nop_fn;
    int target_runs = 0;
    int pause_count = 0;
  } state{isolate, nop_fn};

  class RestartFrameDelegate : public debug::DebugDelegate {
   public:
    explicit RestartFrameDelegate(State* state) : state_(state) {
      v8::debug::SetDebugDelegate(
          reinterpret_cast<v8::Isolate*>(state_->isolate), this);
    }
    ~RestartFrameDelegate() override {
      v8::debug::SetDebugDelegate(
          reinterpret_cast<v8::Isolate*>(state_->isolate), nullptr);
    }

    void BreakProgramRequested(v8::Local<v8::Context>, const std::vector<int>&,
                               v8::debug::BreakReasons) override {
      if (++state_->pause_count == 1) {
        DebuggableStackFrameIterator it(state_->isolate);
        while (!it.done() && !it.is_javascript()) it.Advance();
        CHECK(!it.done());
        DirectHandle<Object> global(state_->isolate->context()->global_object(),
                                    state_->isolate);
        // DisableBreak is active inside OnDebugBreak: calling nop_fn (which has
        // a breakpoint) must not pause.
        CHECK(!Execution::Call(state_->isolate, state_->nop_fn, global, {})
                   .is_null());
        CHECK_EQ(1, state_->pause_count);
        // Schedule restartFrame, then call nop_fn: must not clear
        // restart_frame_id_ or pause.
        state_->isolate->debug()->PrepareRestartFrame(it.javascript_frame(), 0);
        USE(Execution::Call(state_->isolate, state_->nop_fn, global, {}));
        CHECK(state_->isolate->debug()->has_scheduled_restart_frame());
        CHECK_EQ(1, state_->pause_count);
      }
    }

   private:
    State* state_;
  };

  RestartFrameDelegate delegate(&state);
  v8::debug::EnterDebuggingForIsolate(v8_isolate);

  v8::Local<v8::Context> context = v8_isolate->GetCurrentContext();
  v8::Local<v8::Function> target_fn =
      CompileRun(
          "(function target(state_fn) { "
          "  if (state_fn()) { debugger; return 1; } return 2; "
          "})")
          .As<v8::Function>();
  v8::Local<v8::Function> should_pause_fn =
      v8::FunctionTemplate::New(
          v8_isolate,
          [](const v8::FunctionCallbackInfo<v8::Value>& info) {
            auto* st =
                static_cast<State*>(info.Data().As<v8::External>()->Value(
                    v8::kExternalPointerTypeTagDefault));
            info.GetReturnValue().Set(++st->target_runs == 1);
          },
          v8::External::New(v8_isolate, &state,
                            v8::kExternalPointerTypeTagDefault))
          ->GetFunction(context)
          .ToLocalChecked();

  v8::Local<v8::Value> argv[] = {should_pause_fn};
  v8::Local<v8::Value> res =
      target_fn->Call(context, context->Global(), 1, argv).ToLocalChecked();
  CHECK_EQ(2, res->Int32Value(context).FromJust());
  CHECK_EQ(2, state.target_runs);
  // 1st pause: debugger statement; 2nd pause: entry of restarted target().
  CHECK_EQ(2, state.pause_count);

  v8::debug::LeaveDebuggingForIsolate(v8_isolate);
}

TEST_F(WasmBreakpointsTest, ThrowingBreakpointConditionClearsPendingMessage) {
  WasmRunner<void> runner(TestExecutionTier::kLiftoff);
  runner.Build({WASM_NOP});
  runner.SwitchToDebug();

  Isolate* isolate = runner.isolate();
  v8::Isolate* v8_isolate = reinterpret_cast<v8::Isolate*>(isolate);
  DirectHandle<WasmInstanceObject> instance =
      runner.builder().instance_object();
  DirectHandle<Script> script(instance->module_object()->script(), isolate);
  int func_offset =
      runner.builder().GetFunctionAt(runner.function_index())->code.offset();

  debug::DebugDelegate delegate;
  v8::debug::SetDebugDelegate(v8_isolate, &delegate);
  v8::debug::EnterDebuggingForIsolate(v8_isolate);

  v8::HandleScope v8_scope(v8_isolate);
  v8::Local<v8::Context> context = v8_isolate->GetCurrentContext();
  v8::Local<v8::Function> wasm_fn =
      Utils::ToLocal(runner.builder().WrapCode(runner.function_index()));
  CHECK(context->Global()
            ->Set(context,
                  v8::String::NewFromUtf8Literal(v8_isolate, "wasm_fn"),
                  wasm_fn)
            .FromJust());
  const char* source = R"(
    (function() {
      let completed = false;
      const iter = {
        [Symbol.iterator]() { return this; },
        next() { return {value: 1, done: false}; },
        return() {
          wasm_fn();
          completed = true;
          return {done: true};
        },
      };
      try {
        new WeakSet(iter);
        return false;
      } catch (e) {
        return completed && e instanceof TypeError;
      }
    })
  )";
  v8::Local<v8::Function> test_fn =
      v8::Script::Compile(
          context, v8::String::NewFromUtf8(v8_isolate, source).ToLocalChecked())
          .ToLocalChecked()
          ->Run(context)
          .ToLocalChecked()
          .As<v8::Function>();

  // Test both a syntax-error condition (fails in Compiler::GetFunctionFromEval)
  // and a runtime-throwing condition (skips reporting in ReportPendingMessages
  // because of the outer JS catch handler).
  for (const char* condition :
       {"(", "(() => { throw new Error('cond'); })()"}) {
    int code_offset = func_offset + 1;
    Handle<BreakPoint> bp = isolate->factory()->NewBreakPoint(
        1, isolate->factory()->NewStringFromAsciiChecked(condition));
    CHECK(WasmScript::SetBreakPoint(script, &code_offset, bp));
    v8::Local<v8::Value> result =
        test_fn->Call(context, context->Global(), 0, nullptr).ToLocalChecked();
    EXPECT_TRUE(result->IsTrue());
    CHECK(WasmScript::ClearBreakPoint(script, code_offset, bp));
  }

  v8::debug::SetDebugDelegate(v8_isolate, nullptr);
  v8::debug::LeaveDebuggingForIsolate(v8_isolate);
}

#undef WASM_EXEC_TEST_SUITE

}  // namespace wasm
}  // namespace internal
}  // namespace v8
