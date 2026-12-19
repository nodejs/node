// Copyright 2019 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "include/v8-function.h"
#include "src/execution/isolate-inl.h"
#include "src/wasm/c-api.h"
#include "test/wasm-api-tests/wasm-api-test.h"

namespace v8 {
namespace internal {
namespace wasm {

namespace {

own<Trap> DummyCallback(const vec<Val>& args, vec<Val>& results) {
  return nullptr;
}

}  // namespace

TEST_F(WasmCapiTest, StartupErrors) {
  FunctionSig sig(0, 0, nullptr);
  WasmFunctionBuilder* start_func = builder()->AddFunction(&sig);
  start_func->EmitCode({WASM_UNREACHABLE, WASM_END});
  builder()->MarkStartFunction(start_func);
  builder()->AddImport("dummy", &sig);
  Compile();
  own<Trap> trap;

  // Try to make an Instance with non-matching imports.
  own<Func> bad_func = Func::make(store(), cpp_i_i_sig(), DummyCallback);
  vec<Extern*> bad_imports = vec<Extern*>::make(bad_func.get());
  own<Instance> instance =
      Instance::make(store(), module(), bad_imports, &trap);
  EXPECT_EQ(nullptr, instance);
  EXPECT_NE(nullptr, trap);
  EXPECT_STREQ(
      "Uncaught LinkError: instantiation: Import #0 \"\" \"dummy\": "
      "imported function does not match the expected type",
      trap->message().get());
  EXPECT_EQ(nullptr, trap->origin());
  // Don't crash if there is no {trap}.
  instance = Instance::make(store(), module(), bad_imports, nullptr);
  EXPECT_EQ(nullptr, instance);

  // Try to make an instance with a {start} function that traps.
  own<FuncType> good_sig =
      FuncType::make(ownvec<ValType>::make(), ownvec<ValType>::make());
  own<Func> good_func = Func::make(store(), good_sig.get(), DummyCallback);
  vec<Extern*> good_imports = vec<Extern*>::make(good_func.get());
  Isolate* isolate = reinterpret_cast<::wasm::StoreImpl*>(store())->i_isolate();
  instance = Instance::make(store(), module(), good_imports, &trap);
  EXPECT_EQ(nullptr, instance);
  EXPECT_NE(nullptr, trap);
  EXPECT_FALSE(isolate->has_pending_message());
  EXPECT_STREQ("Uncaught RuntimeError: unreachable", trap->message().get());
  EXPECT_NE(nullptr, trap->origin());
  // Don't crash if there is no {trap}.
  instance = Instance::make(store(), module(), good_imports, nullptr);
  EXPECT_EQ(nullptr, instance);
  EXPECT_FALSE(isolate->has_pending_message());

  // Also test Instance::make when an outer JS try/catch is on the stack (with
  // no v8::TryCatch), so ReportPendingMessages does not clear pending_message_
  // before SyncInstantiate returns to Instance::make.
  struct State {
    Store* store;
    const Module* module;
    const vec<Extern*>* imports;
    Isolate* isolate;
  } state{store(), module(), &good_imports, isolate};
  ::wasm::StoreImpl* store_impl = reinterpret_cast<::wasm::StoreImpl*>(store());
  v8::Isolate* v8_isolate = store_impl->isolate();
  v8::Isolate::Scope isolate_scope(v8_isolate);
  v8::HandleScope handle_scope(v8_isolate);
  v8::Local<v8::Context> context = store_impl->context();
  v8::Context::Scope context_scope(context);
  v8::Local<v8::Function> run_make =
      v8::FunctionTemplate::New(
          v8_isolate,
          [](const v8::FunctionCallbackInfo<v8::Value>& info) {
            auto* s = static_cast<State*>(info.Data().As<v8::External>()->Value(
                v8::kExternalPointerTypeTagDefault));
            own<Trap> inner_trap;
            own<Instance> inst =
                Instance::make(s->store, s->module, *s->imports, &inner_trap);
            EXPECT_EQ(nullptr, inst);
            EXPECT_NE(nullptr, inner_trap);
            EXPECT_FALSE(s->isolate->has_pending_message());
            inst = Instance::make(s->store, s->module, *s->imports, nullptr);
            EXPECT_EQ(nullptr, inst);
            EXPECT_FALSE(s->isolate->has_pending_message());
          },
          v8::External::New(v8_isolate, &state,
                            v8::kExternalPointerTypeTagDefault))
          ->GetFunction(context)
          .ToLocalChecked();
  CHECK(context->Global()
            ->Set(context,
                  v8::String::NewFromUtf8Literal(v8_isolate, "run_make"),
                  run_make)
            .FromJust());
  v8::Local<v8::Script> script =
      v8::Script::Compile(
          context,
          v8::String::NewFromUtf8Literal(
              v8_isolate, "try { run_make(); } catch (e) { throw e; }"))
          .ToLocalChecked();
  EXPECT_FALSE(script->Run(context).IsEmpty());
}

}  // namespace wasm
}  // namespace internal
}  // namespace v8
