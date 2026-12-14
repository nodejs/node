// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "include/v8-data.h"
#include "include/v8-external.h"
#include "include/v8-function.h"
#include "src/flags/flags.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"
#if V8_ENABLE_WEBASSEMBLY
#include "include/v8-wasm.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace {

using ModuleTest = v8::TestWithContext;

using v8::Context;
using v8::Data;
using v8::FixedArray;
using v8::HandleScope;
using v8::Int32;
using v8::Isolate;
using v8::Local;
using v8::Location;
using v8::MaybeLocal;
using v8::Module;
using v8::ModuleRequest;
using v8::Object;
using v8::Promise;
using v8::ScriptCompiler;
using v8::ScriptOrigin;
using v8::String;
using v8::Value;

ScriptOrigin ModuleOrigin(Local<v8::Value> resource_name, Isolate* isolate) {
  ScriptOrigin origin(resource_name, 0, 0, false, -1, Local<v8::Value>(), false,
                      false, true);
  return origin;
}

static v8::Global<Module> dep1_global;
static v8::Global<Module> dep2_global;
MaybeLocal<Module> ResolveCallback(Local<Context> context,
                                   Local<String> specifier,
                                   Local<FixedArray> import_attributes,
                                   Local<Module> referrer) {
  CHECK_EQ(0, import_attributes->Length());
  Isolate* isolate = Isolate::GetCurrent();
  if (specifier->StrictEquals(
          String::NewFromUtf8(isolate, "./dep1.js").ToLocalChecked())) {
    return dep1_global.Get(isolate);
  } else if (specifier->StrictEquals(
                 String::NewFromUtf8(isolate, "./dep2.js").ToLocalChecked())) {
    return dep2_global.Get(isolate);
  } else {
    isolate->ThrowException(
        String::NewFromUtf8(isolate, "boom").ToLocalChecked());
    return MaybeLocal<Module>();
  }
}

TEST_F(ModuleTest, ModuleInstantiationFailures1) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<Module> module;
  {
    Local<String> source_text = NewString(
        "import './foo.js';\n"
        "export {} from './bar.js';");
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    Local<FixedArray> module_requests = module->GetModuleRequests();
    CHECK_EQ(2, module_requests->Length());
    CHECK(module_requests->Get(0)->IsModuleRequest());
    Local<ModuleRequest> module_request_0 =
        module_requests->Get(0).As<ModuleRequest>();
    CHECK(
        NewString("./foo.js")->StrictEquals(module_request_0->GetSpecifier()));
    int offset = module_request_0->GetSourceOffset();
    CHECK_EQ(7, offset);
    Location loc = module->SourceOffsetToLocation(offset);
    CHECK_EQ(0, loc.GetLineNumber());
    CHECK_EQ(7, loc.GetColumnNumber());
    CHECK_EQ(0, module_request_0->GetImportAttributes()->Length());

    CHECK(module_requests->Get(1)->IsModuleRequest());
    Local<ModuleRequest> module_request_1 =
        module_requests->Get(1).As<ModuleRequest>();
    CHECK(
        NewString("./bar.js")->StrictEquals(module_request_1->GetSpecifier()));
    offset = module_request_1->GetSourceOffset();
    CHECK_EQ(34, offset);
    loc = module->SourceOffsetToLocation(offset);
    CHECK_EQ(1, loc.GetLineNumber());
    CHECK_EQ(15, loc.GetColumnNumber());
    CHECK_EQ(0, module_request_1->GetImportAttributes()->Length());
  }

  // Instantiation should fail.
  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(module->InstantiateModule(context(), ResolveCallback).IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()->StrictEquals(NewString("boom")));
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  }

  // Start over again...
  {
    Local<String> source_text = NewString(
        "import './dep1.js';\n"
        "export {} from './bar.js';");
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  }

  // dep1.js
  {
    Local<String> source_text = NewString("");
    ScriptOrigin origin = ModuleOrigin(NewString("dep1.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> dep1 =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    dep1_global.Reset(isolate(), dep1);
  }

  // Instantiation should fail because a sub-module fails to resolve.
  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(module->InstantiateModule(context(), ResolveCallback).IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()->StrictEquals(NewString("boom")));
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  }

  CHECK(!try_catch.HasCaught());

  dep1_global.Reset();
}

static v8::Global<Module> fooModule_global;
static v8::Global<Module> barModule_global;
MaybeLocal<Module> ResolveCallbackWithImportAttributes(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  Isolate* isolate = Isolate::GetCurrent();
  if (specifier->StrictEquals(
          String::NewFromUtf8(isolate, "./foo.js").ToLocalChecked())) {
    CHECK_EQ(0, import_attributes->Length());

    return fooModule_global.Get(isolate);
  } else if (specifier->StrictEquals(
                 String::NewFromUtf8(isolate, "./bar.js").ToLocalChecked())) {
    CHECK_EQ(3, import_attributes->Length());
    Local<String> attribute_key =
        import_attributes->Get(0).As<Value>().As<String>();
    CHECK(String::NewFromUtf8(isolate, "a")
              .ToLocalChecked()
              ->StrictEquals(attribute_key));
    Local<String> attribute_value =
        import_attributes->Get(1).As<Value>().As<String>();
    CHECK(String::NewFromUtf8(isolate, "b")
              .ToLocalChecked()
              ->StrictEquals(attribute_value));
    Local<Data> attribute_source_offset_object = import_attributes->Get(2);
    Local<Int32> attribute_source_offset_int32 =
        attribute_source_offset_object.As<Value>()
            ->ToInt32(context)
            .ToLocalChecked();
    int32_t attribute_source_offset = attribute_source_offset_int32->Value();
    CHECK_EQ(61, attribute_source_offset);
    Location loc = referrer->SourceOffsetToLocation(attribute_source_offset);
    CHECK_EQ(1, loc.GetLineNumber());
    CHECK_EQ(33, loc.GetColumnNumber());

    return barModule_global.Get(isolate);
  } else {
    isolate->ThrowException(
        String::NewFromUtf8(isolate, "boom").ToLocalChecked());
    return MaybeLocal<Module>();
  }
}

TEST_F(ModuleTest, ModuleInstantiationWithImportAttributes) {
  bool prev_import_attributes = i::v8_flags.harmony_import_attributes;
  i::v8_flags.harmony_import_attributes.Set(true);
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<Module> module;
  {
    Local<String> source_text = NewString(
        "import './foo.js' with { };\n"
        "export {} from './bar.js' with { a: 'b' };");
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    Local<FixedArray> module_requests = module->GetModuleRequests();
    CHECK_EQ(2, module_requests->Length());
    Local<ModuleRequest> module_request_0 =
        module_requests->Get(0).As<ModuleRequest>();
    CHECK(
        NewString("./foo.js")->StrictEquals(module_request_0->GetSpecifier()));
    int offset = module_request_0->GetSourceOffset();
    CHECK_EQ(7, offset);
    Location loc = module->SourceOffsetToLocation(offset);
    CHECK_EQ(0, loc.GetLineNumber());
    CHECK_EQ(7, loc.GetColumnNumber());
    CHECK_EQ(0, module_request_0->GetImportAttributes()->Length());

    Local<ModuleRequest> module_request_1 =
        module_requests->Get(1).As<ModuleRequest>();
    CHECK(
        NewString("./bar.js")->StrictEquals(module_request_1->GetSpecifier()));
    offset = module_request_1->GetSourceOffset();
    CHECK_EQ(43, offset);
    loc = module->SourceOffsetToLocation(offset);
    CHECK_EQ(1, loc.GetLineNumber());
    CHECK_EQ(15, loc.GetColumnNumber());

    Local<FixedArray> import_attributes_1 =
        module_request_1->GetImportAttributes();
    CHECK_EQ(3, import_attributes_1->Length());
    Local<String> attribute_key = import_attributes_1->Get(0).As<String>();
    CHECK(NewString("a")->StrictEquals(attribute_key));
    Local<String> attribute_value = import_attributes_1->Get(1).As<String>();
    CHECK(NewString("b")->StrictEquals(attribute_value));
    int32_t attribute_source_offset =
        import_attributes_1->Get(2).As<Int32>()->Value();
    CHECK_EQ(61, attribute_source_offset);
    loc = module->SourceOffsetToLocation(attribute_source_offset);
    CHECK_EQ(1, loc.GetLineNumber());
    CHECK_EQ(33, loc.GetColumnNumber());
  }

  // foo.js
  {
    Local<String> source_text = NewString("Object.expando = 40");
    ScriptOrigin origin = ModuleOrigin(NewString("foo.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> fooModule =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    fooModule_global.Reset(isolate(), fooModule);
  }

  // bar.js
  {
    Local<String> source_text = NewString("Object.expando += 2");
    ScriptOrigin origin = ModuleOrigin(NewString("bar.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> barModule =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    barModule_global.Reset(isolate(), barModule);
  }

  CHECK(
      module->InstantiateModule(context(), ResolveCallbackWithImportAttributes)
          .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());

  MaybeLocal<Value> result = module->Evaluate(context());
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  Local<Promise> promise = Local<Promise>::Cast(result.ToLocalChecked());
  CHECK_EQ(promise->State(), v8::Promise::kFulfilled);
  CHECK(promise->Result()->IsUndefined());

  // TODO(v8:12781): One IsInt32 matcher be added in
  // gmock-support.h, we could use IsInt32 to replace
  // this.
  {
    Local<Value> res = RunJS("Object.expando");
    CHECK(res->IsInt32());
    CHECK_EQ(42, res->Int32Value(context()).FromJust());
  }
  CHECK(!try_catch.HasCaught());
  i::v8_flags.harmony_import_attributes.Set(prev_import_attributes);

  fooModule_global.Reset();
  barModule_global.Reset();
}

TEST_F(ModuleTest, ModuleInstantiationFailures2) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  // root1.js
  Local<Module> root;
  {
    Local<String> source_text =
        NewString("import './dep1.js'; import './dep2.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("root1.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    root = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  }

  // dep1.js
  Local<Module> dep1;
  {
    Local<String> source_text = NewString("export let x = 42");
    ScriptOrigin origin = ModuleOrigin(NewString("dep1.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    dep1 = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    dep1_global.Reset(isolate(), dep1);
  }

  // dep2.js
  Local<Module> dep2;
  {
    Local<String> source_text = NewString("import {foo} from './dep3.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("dep2.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    dep2 = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    dep2_global.Reset(isolate(), dep2);
  }

  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(root->InstantiateModule(context(), ResolveCallback).IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()->StrictEquals(NewString("boom")));
    CHECK_EQ(Module::kUninstantiated, root->GetStatus());
    CHECK_EQ(Module::kUninstantiated, dep1->GetStatus());
    CHECK_EQ(Module::kUninstantiated, dep2->GetStatus());
  }

  // Change dep2.js
  {
    Local<String> source_text = NewString("import {foo} from './dep2.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("dep2.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    dep2 = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    dep2_global.Reset(isolate(), dep2);
  }

  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(root->InstantiateModule(context(), ResolveCallback).IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(!inner_try_catch.Exception()->StrictEquals(NewString("boom")));
    CHECK_EQ(Module::kUninstantiated, root->GetStatus());
    CHECK_EQ(Module::kInstantiated, dep1->GetStatus());
    CHECK_EQ(Module::kUninstantiated, dep2->GetStatus());
  }

  // Change dep2.js again
  {
    Local<String> source_text = NewString("import {foo} from './dep3.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("dep2.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    dep2 = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    dep2_global.Reset(isolate(), dep2);
  }

  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(root->InstantiateModule(context(), ResolveCallback).IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()->StrictEquals(NewString("boom")));
    CHECK_EQ(Module::kUninstantiated, root->GetStatus());
    CHECK_EQ(Module::kInstantiated, dep1->GetStatus());
    CHECK_EQ(Module::kUninstantiated, dep2->GetStatus());
  }

  dep1_global.Reset();
  dep2_global.Reset();
}

static MaybeLocal<Module> CompileSpecifierAsModuleResolveCallback(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  CHECK_EQ(0, import_attributes->Length());
  Isolate* isolate = Isolate::GetCurrent();
  ScriptOrigin origin = ModuleOrigin(
      String::NewFromUtf8(isolate, "module.js").ToLocalChecked(), isolate);
  ScriptCompiler::Source source(specifier, origin);
  return ScriptCompiler::CompileModule(isolate, &source).ToLocalChecked();
}

TEST_F(ModuleTest, ModuleEvaluation) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<String> source_text = NewString(
      "import 'Object.expando = 5';"
      "import 'Object.expando *= 2';");
  ScriptOrigin origin = ModuleOrigin(
      String::NewFromUtf8(isolate(), "file.js").ToLocalChecked(), isolate());

  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module
            ->InstantiateModule(context(),
                                CompileSpecifierAsModuleResolveCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());

  MaybeLocal<Value> result = module->Evaluate(context());
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  Local<Promise> promise = result.ToLocalChecked().As<Promise>();
  CHECK_EQ(promise->State(), v8::Promise::kFulfilled);
  CHECK(promise->Result()->IsUndefined());
  // TODO(v8:12781): One IsInt32 matcher be added in
  // gmock-support.h, we could use IsInt32 to replace
  // this.
  {
    Local<Value> res = RunJS("Object.expando");
    CHECK(res->IsInt32());
    CHECK_EQ(10, res->Int32Value(context()).FromJust());
  }
  CHECK(!try_catch.HasCaught());
}

TEST_F(ModuleTest, ModuleEvaluationError1) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<String> source_text =
      NewString("Object.x = (Object.x || 0) + 1; throw 'boom';");
  ScriptOrigin origin = ModuleOrigin(
      String::NewFromUtf8(isolate(), "file.js").ToLocalChecked(), isolate());

  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module
            ->InstantiateModule(context(),
                                CompileSpecifierAsModuleResolveCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());

  {
    v8::TryCatch inner_try_catch(isolate());
    MaybeLocal<Value> result = module->Evaluate(context());
    CHECK_EQ(Module::kErrored, module->GetStatus());
    Local<Value> exception = module->GetException();
    CHECK(exception->StrictEquals(NewString("boom")));
    // TODO(v8:12781): One IsInt32 matcher be added in
    // gmock-support.h, we could use IsInt32 to replace
    // this.
    {
      Local<Value> res = RunJS("Object.x");
      CHECK(res->IsInt32());
      CHECK_EQ(1, res->Int32Value(context()).FromJust());
    }
    // With top level await, we do not throw and errored evaluation returns
    // a rejected promise with the exception.
    CHECK(!inner_try_catch.HasCaught());
    Local<Promise> promise = result.ToLocalChecked().As<Promise>();
    CHECK_EQ(promise->State(), v8::Promise::kRejected);
    CHECK_EQ(promise->Result(), module->GetException());
  }

  {
    v8::TryCatch inner_try_catch(isolate());
    MaybeLocal<Value> result = module->Evaluate(context());
    CHECK_EQ(Module::kErrored, module->GetStatus());
    Local<Value> exception = module->GetException();
    CHECK(exception->StrictEquals(NewString("boom")));
    // TODO(v8:12781): One IsInt32 matcher be added in
    // gmock-support.h, we could use IsInt32 to replace
    // this.
    {
      Local<Value> res = RunJS("Object.x");
      CHECK(res->IsInt32());
      CHECK_EQ(1, res->Int32Value(context()).FromJust());
    }

    // With top level await, we do not throw and errored evaluation returns
    // a rejected promise with the exception.
    CHECK(!inner_try_catch.HasCaught());
    Local<Promise> promise = result.ToLocalChecked().As<Promise>();
    CHECK_EQ(promise->State(), v8::Promise::kRejected);
    CHECK_EQ(promise->Result(), module->GetException());
  }

  CHECK(!try_catch.HasCaught());
}

static v8::Global<Module> failure_module_global;
static v8::Global<Module> dependent_module_global;
MaybeLocal<Module> ResolveCallbackForModuleEvaluationError2(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  CHECK_EQ(0, import_attributes->Length());
  Isolate* isolate = Isolate::GetCurrent();
  if (specifier->StrictEquals(
          String::NewFromUtf8(isolate, "./failure.js").ToLocalChecked())) {
    return failure_module_global.Get(isolate);
  } else {
    CHECK(specifier->StrictEquals(
        String::NewFromUtf8(isolate, "./dependent.js").ToLocalChecked()));
    return dependent_module_global.Get(isolate);
  }
}

TEST_F(ModuleTest, ModuleEvaluationError2) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<String> failure_text = NewString("throw 'boom';");
  ScriptOrigin failure_origin =
      ModuleOrigin(NewString("failure.js"), isolate());
  ScriptCompiler::Source failure_source(failure_text, failure_origin);
  Local<Module> failure_module =
      ScriptCompiler::CompileModule(isolate(), &failure_source)
          .ToLocalChecked();
  failure_module_global.Reset(isolate(), failure_module);
  CHECK_EQ(Module::kUninstantiated, failure_module->GetStatus());
  CHECK(failure_module
            ->InstantiateModule(context(),
                                ResolveCallbackForModuleEvaluationError2)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, failure_module->GetStatus());

  {
    v8::TryCatch inner_try_catch(isolate());
    MaybeLocal<Value> result = failure_module->Evaluate(context());
    CHECK_EQ(Module::kErrored, failure_module->GetStatus());
    Local<Value> exception = failure_module->GetException();
    CHECK(exception->StrictEquals(NewString("boom")));

    // With top level await, we do not throw and errored evaluation returns
    // a rejected promise with the exception.
    CHECK(!inner_try_catch.HasCaught());
    Local<Promise> promise = result.ToLocalChecked().As<Promise>();
    CHECK_EQ(promise->State(), v8::Promise::kRejected);
    CHECK_EQ(promise->Result(), failure_module->GetException());
  }

  Local<String> dependent_text =
      NewString("import './failure.js'; export const c = 123;");
  ScriptOrigin dependent_origin =
      ModuleOrigin(NewString("dependent.js"), isolate());
  ScriptCompiler::Source dependent_source(dependent_text, dependent_origin);
  Local<Module> dependent_module =
      ScriptCompiler::CompileModule(isolate(), &dependent_source)
          .ToLocalChecked();
  dependent_module_global.Reset(isolate(), dependent_module);
  CHECK_EQ(Module::kUninstantiated, dependent_module->GetStatus());
  CHECK(dependent_module
            ->InstantiateModule(context(),
                                ResolveCallbackForModuleEvaluationError2)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, dependent_module->GetStatus());

  {
    v8::TryCatch inner_try_catch(isolate());
    MaybeLocal<Value> result = dependent_module->Evaluate(context());
    CHECK_EQ(Module::kErrored, dependent_module->GetStatus());
    Local<Value> exception = dependent_module->GetException();
    CHECK(exception->StrictEquals(NewString("boom")));
    CHECK_EQ(exception, failure_module->GetException());

    // With top level await, we do not throw and errored evaluation returns
    // a rejected promise with the exception.
    CHECK(!inner_try_catch.HasCaught());
    Local<Promise> promise = result.ToLocalChecked().As<Promise>();
    CHECK_EQ(promise->State(), v8::Promise::kRejected);
    CHECK_EQ(promise->Result(), failure_module->GetException());
    CHECK(failure_module->GetException()->StrictEquals(NewString("boom")));
  }

  CHECK(!try_catch.HasCaught());

  failure_module_global.Reset();
  dependent_module_global.Reset();
}

TEST_F(ModuleTest, ModuleEvaluationCompletion1) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  const char* sources[] = {
      "",
      "var a = 1",
      "import '42'",
      "export * from '42'",
      "export {} from '42'",
      "export {}",
      "var a = 1; export {a}",
      "export function foo() {}",
      "export class C extends null {}",
      "export let a = 1",
      "export default 1",
      "export default function foo() {}",
      "export default function () {}",
      "export default (function () {})",
      "export default class C extends null {}",
      "export default (class C extends null {})",
      "for (var i = 0; i < 5; ++i) {}",
  };

  for (auto src : sources) {
    Local<String> source_text = NewString(src);
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    CHECK_EQ(Module::kInstantiated, module->GetStatus());

    // Evaluate twice.
    Local<Value> result_1 = module->Evaluate(context()).ToLocalChecked();
    CHECK_EQ(Module::kEvaluated, module->GetStatus());
    Local<Value> result_2 = module->Evaluate(context()).ToLocalChecked();
    CHECK_EQ(Module::kEvaluated, module->GetStatus());

    Local<Promise> promise = result_1.As<Promise>();
    CHECK_EQ(promise->State(), v8::Promise::kFulfilled);
    CHECK(promise->Result()->IsUndefined());

    // Second evaluation should return the same promise.
    Local<Promise> promise_too = result_2.As<Promise>();
    CHECK_EQ(promise, promise_too);
    CHECK_EQ(promise_too->State(), v8::Promise::kFulfilled);
    CHECK(promise_too->Result()->IsUndefined());
  }
  CHECK(!try_catch.HasCaught());
}

TEST_F(ModuleTest, ModuleEvaluationCompletion2) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  const char* sources[] = {
      "'gaga'; ",
      "'gaga'; var a = 1",
      "'gaga'; import '42'",
      "'gaga'; export * from '42'",
      "'gaga'; export {} from '42'",
      "'gaga'; export {}",
      "'gaga'; var a = 1; export {a}",
      "'gaga'; export function foo() {}",
      "'gaga'; export class C extends null {}",
      "'gaga'; export let a = 1",
      "'gaga'; export default 1",
      "'gaga'; export default function foo() {}",
      "'gaga'; export default function () {}",
      "'gaga'; export default (function () {})",
      "'gaga'; export default class C extends null {}",
      "'gaga'; export default (class C extends null {})",
  };

  for (auto src : sources) {
    Local<String> source_text = NewString(src);
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    CHECK_EQ(Module::kInstantiated, module->GetStatus());

    Local<Value> result_1 = module->Evaluate(context()).ToLocalChecked();
    CHECK_EQ(Module::kEvaluated, module->GetStatus());

    Local<Value> result_2 = module->Evaluate(context()).ToLocalChecked();
    CHECK_EQ(Module::kEvaluated, module->GetStatus());
    Local<Promise> promise = result_1.As<Promise>();
    CHECK_EQ(promise->State(), v8::Promise::kFulfilled);
    CHECK(promise->Result()->IsUndefined());

    // Second Evaluation should return the same promise.
    Local<Promise> promise_too = result_2.As<Promise>();
    CHECK_EQ(promise, promise_too);
    CHECK_EQ(promise_too->State(), v8::Promise::kFulfilled);
    CHECK(promise_too->Result()->IsUndefined());
  }
  CHECK(!try_catch.HasCaught());
}

TEST_F(ModuleTest, ModuleNamespace) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<v8::Object> ReferenceError =
      RunJS("ReferenceError")->ToObject(context()).ToLocalChecked();

  Local<String> source_text = NewString(
      "import {a, b} from 'export var a = 1; export let b = 2';"
      "export function geta() {return a};"
      "export function getb() {return b};"
      "export let radio = 3;"
      "export var gaga = 4;");
  ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module
            ->InstantiateModule(context(),
                                CompileSpecifierAsModuleResolveCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  Local<Value> ns = module->GetModuleNamespace();
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  Local<v8::Object> nsobj = ns->ToObject(context()).ToLocalChecked();
  CHECK_EQ(nsobj->GetCreationContext(isolate()).ToLocalChecked(), context());

  // a, b
  CHECK(nsobj->Get(context(), NewString("a")).ToLocalChecked()->IsUndefined());
  CHECK(nsobj->Get(context(), NewString("b")).ToLocalChecked()->IsUndefined());

  // geta
  {
    auto geta = nsobj->Get(context(), NewString("geta")).ToLocalChecked();
    auto a = geta.As<v8::Function>()
                 ->Call(context(), geta, 0, nullptr)
                 .ToLocalChecked();
    CHECK(a->IsUndefined());
  }

  // getb
  {
    v8::TryCatch inner_try_catch(isolate());
    auto getb = nsobj->Get(context(), NewString("getb")).ToLocalChecked();
    CHECK(getb.As<v8::Function>()->Call(context(), getb, 0, nullptr).IsEmpty());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()
              ->InstanceOf(context(), ReferenceError)
              .FromJust());
  }

  // radio
  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(nsobj->Get(context(), NewString("radio")).IsEmpty());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()
              ->InstanceOf(context(), ReferenceError)
              .FromJust());
  }

  // gaga
  {
    auto gaga = nsobj->Get(context(), NewString("gaga")).ToLocalChecked();
    CHECK(gaga->IsUndefined());
  }

  CHECK(!try_catch.HasCaught());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  module->Evaluate(context()).ToLocalChecked();
  CHECK_EQ(Module::kEvaluated, module->GetStatus());

  // geta
  {
    auto geta = nsobj->Get(context(), NewString("geta")).ToLocalChecked();
    auto a = geta.As<v8::Function>()
                 ->Call(context(), geta, 0, nullptr)
                 .ToLocalChecked();
    CHECK_EQ(1, a->Int32Value(context()).FromJust());
  }

  // getb
  {
    auto getb = nsobj->Get(context(), NewString("getb")).ToLocalChecked();
    auto b = getb.As<v8::Function>()
                 ->Call(context(), getb, 0, nullptr)
                 .ToLocalChecked();
    CHECK_EQ(2, b->Int32Value(context()).FromJust());
  }

  // radio
  {
    auto radio = nsobj->Get(context(), NewString("radio")).ToLocalChecked();
    CHECK_EQ(3, radio->Int32Value(context()).FromJust());
  }

  // gaga
  {
    auto gaga = nsobj->Get(context(), NewString("gaga")).ToLocalChecked();
    CHECK_EQ(4, gaga->Int32Value(context()).FromJust());
  }
  CHECK(!try_catch.HasCaught());
}

TEST_F(ModuleTest, ModuleEvaluationTopLevelAwait) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());
  const char* sources[] = {
      "await 42",
      "import 'await 42';",
      "import '42'; import 'await 42';",
  };

  for (auto src : sources) {
    Local<String> source_text = NewString(src);
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    CHECK_EQ(Module::kInstantiated, module->GetStatus());
    Local<Promise> promise =
        Local<Promise>::Cast(module->Evaluate(context()).ToLocalChecked());
    CHECK_EQ(Module::kEvaluated, module->GetStatus());
    CHECK_EQ(promise->State(), v8::Promise::kFulfilled);
    CHECK(promise->Result()->IsUndefined());
    CHECK(!try_catch.HasCaught());
  }
}

TEST_F(ModuleTest, ModuleEvaluationTopLevelAwaitError) {
  HandleScope scope(isolate());
  const char* sources[] = {
      "await 42; throw 'boom';",
      "import 'await 42; throw \"boom\";';",
      "import '42'; import 'await 42; throw \"boom\";';",
  };

  for (auto src : sources) {
    v8::TryCatch try_catch(isolate());
    Local<String> source_text = NewString(src);
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    CHECK_EQ(Module::kInstantiated, module->GetStatus());
    Local<Promise> promise =
        Local<Promise>::Cast(module->Evaluate(context()).ToLocalChecked());
    CHECK_EQ(Module::kErrored, module->GetStatus());
    CHECK_EQ(promise->State(), v8::Promise::kRejected);
    CHECK(promise->Result()->StrictEquals(NewString("boom")));
    CHECK(module->GetException()->StrictEquals(NewString("boom")));

    // TODO(cbruni) I am not sure, but this might not be supposed to throw
    // because it is async.
    CHECK(!try_catch.HasCaught());
  }
}

namespace {
struct DynamicImportData {
  DynamicImportData(Isolate* isolate_, Local<Promise::Resolver> resolver_,
                    Local<Context> context_, bool should_resolve_)
      : isolate(isolate_), should_resolve(should_resolve_) {
    resolver.Reset(isolate, resolver_);
    context.Reset(isolate, context_);
  }

  Isolate* isolate;
  v8::Global<Promise::Resolver> resolver;
  v8::Global<Context> context;
  bool should_resolve;
};

void DoHostImportModuleDynamically(v8::Local<v8::Data> data) {
  std::unique_ptr<DynamicImportData> import_data_(
      static_cast<DynamicImportData*>(
          data.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault)));
  Isolate* isolate(import_data_->isolate);
  HandleScope handle_scope(isolate);

  Local<Promise::Resolver> resolver(import_data_->resolver.Get(isolate));
  Local<Context> realm(import_data_->context.Get(isolate));
  Context::Scope context_scope(realm);

  if (import_data_->should_resolve) {
    resolver->Resolve(realm, True(isolate)).ToChecked();
  } else {
    resolver
        ->Reject(realm, String::NewFromUtf8(isolate, "boom").ToLocalChecked())
        .ToChecked();
  }
}

v8::MaybeLocal<v8::Promise> HostImportModuleDynamicallyCallbackResolve(
    Local<Context> context, Local<Data> host_defined_options,
    Local<Value> resource_name, Local<String> specifier,
    Local<FixedArray> import_attributes) {
  Isolate* isolate = Isolate::GetCurrent();
  Local<v8::Promise::Resolver> resolver =
      v8::Promise::Resolver::New(context).ToLocalChecked();
  DynamicImportData* data =
      new DynamicImportData(isolate, resolver, context, true);
  context->GetMicrotaskQueue()->EnqueueMicrotask(
      isolate, DoHostImportModuleDynamically,
      v8::External::New(isolate, data, v8::kExternalPointerTypeTagDefault));
  return resolver->GetPromise();
}

v8::MaybeLocal<v8::Promise> HostImportModuleDynamicallyCallbackReject(
    Local<Context> context, Local<Data> host_defined_options,
    Local<Value> resource_name, Local<String> specifier,
    Local<FixedArray> import_attributes) {
  Isolate* isolate = Isolate::GetCurrent();
  Local<v8::Promise::Resolver> resolver =
      v8::Promise::Resolver::New(context).ToLocalChecked();
  DynamicImportData* data =
      new DynamicImportData(isolate, resolver, context, false);
  context->GetMicrotaskQueue()->EnqueueMicrotask(
      isolate, DoHostImportModuleDynamically,
      v8::External::New(isolate, data, v8::kExternalPointerTypeTagDefault));
  return resolver->GetPromise();
}

}  // namespace

TEST_F(ModuleTest, ModuleEvaluationTopLevelAwaitDynamicImport) {
  HandleScope scope(isolate());
  isolate()->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
  isolate()->SetHostImportModuleDynamicallyCallback(
      HostImportModuleDynamicallyCallbackResolve);
  v8::TryCatch try_catch(isolate());
  const char* sources[] = {
      "await import('foo');",
      "import 'await import(\"foo\");';",
      "import '42'; import 'await import(\"foo\");';",
  };

  for (auto src : sources) {
    Local<String> source_text = NewString(src);
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    CHECK_EQ(Module::kInstantiated, module->GetStatus());

    Local<Promise> promise =
        Local<Promise>::Cast(module->Evaluate(context()).ToLocalChecked());
    CHECK_EQ(Module::kEvaluated, module->GetStatus());
    CHECK_EQ(promise->State(), v8::Promise::kPending);
    CHECK(!try_catch.HasCaught());

    isolate()->PerformMicrotaskCheckpoint();
    CHECK_EQ(promise->State(), v8::Promise::kFulfilled);
  }
}

TEST_F(ModuleTest, ModuleEvaluationTopLevelAwaitDynamicImportError) {
  HandleScope scope(isolate());
  isolate()->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
  isolate()->SetHostImportModuleDynamicallyCallback(
      HostImportModuleDynamicallyCallbackReject);
  v8::TryCatch try_catch(isolate());
  const char* sources[] = {
      "await import('foo');",
      "import 'await import(\"foo\");';",
      "import '42'; import 'await import(\"foo\");';",
  };

  for (auto src : sources) {
    Local<String> source_text = NewString(src);
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    CHECK_EQ(Module::kInstantiated, module->GetStatus());

    Local<Promise> promise =
        Local<Promise>::Cast(module->Evaluate(context()).ToLocalChecked());
    CHECK_EQ(Module::kEvaluated, module->GetStatus());
    CHECK_EQ(promise->State(), v8::Promise::kPending);
    CHECK(!try_catch.HasCaught());

    isolate()->PerformMicrotaskCheckpoint();
    CHECK_EQ(Module::kErrored, module->GetStatus());
    CHECK_EQ(promise->State(), v8::Promise::kRejected);
    CHECK(promise->Result()->StrictEquals(NewString("boom")));
    CHECK(module->GetException()->StrictEquals(NewString("boom")));
    CHECK(!try_catch.HasCaught());
  }
}

TEST_F(ModuleTest, TerminateExecutionTopLevelAwaitSync) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  context()
      ->Global()
      ->Set(context(), NewString("terminate"),
            v8::Function::New(context(),
                              [](const v8::FunctionCallbackInfo<Value>& info) {
                                info.GetIsolate()->TerminateExecution();
                              })
                .ToLocalChecked())
      .ToChecked();

  Local<String> source_text = NewString("terminate(); while (true) {}");
  ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK(module
            ->InstantiateModule(context(),
                                CompileSpecifierAsModuleResolveCallback)
            .FromJust());

  CHECK(module->Evaluate(context()).IsEmpty());
  CHECK(try_catch.HasCaught());
  CHECK(try_catch.HasTerminated());
  CHECK_EQ(module->GetStatus(), Module::kErrored);
  CHECK_EQ(module->GetException(), v8::Null(isolate()));
  isolate()->CancelTerminateExecution();
}

TEST_F(ModuleTest, TerminateExecutionTopLevelAwaitAsync) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  context()
      ->Global()
      ->Set(context(), NewString("terminate"),
            v8::Function::New(context(),
                              [](const v8::FunctionCallbackInfo<Value>& info) {
                                info.GetIsolate()->TerminateExecution();
                              })
                .ToLocalChecked())
      .ToChecked();

  Local<Promise::Resolver> eval_promise =
      Promise::Resolver::New(context()).ToLocalChecked();
  context()
      ->Global()
      ->Set(context(), NewString("evalPromise"), eval_promise)
      .ToChecked();

  Local<String> source_text =
      NewString("await evalPromise; terminate(); while (true) {}");
  ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK(module
            ->InstantiateModule(context(),
                                CompileSpecifierAsModuleResolveCallback)
            .FromJust());

  Local<Promise> promise =
      Local<Promise>::Cast(module->Evaluate(context()).ToLocalChecked());
  CHECK_EQ(module->GetStatus(), Module::kEvaluated);
  CHECK_EQ(promise->State(), Promise::PromiseState::kPending);
  CHECK(!try_catch.HasCaught());
  CHECK(!try_catch.HasTerminated());

  eval_promise->Resolve(context(), v8::Undefined(isolate())).ToChecked();

  CHECK(try_catch.HasCaught());
  CHECK(try_catch.HasTerminated());
  CHECK_EQ(promise->State(), Promise::PromiseState::kPending);

  // The termination exception doesn't trigger the module's
  // catch handler, so the module isn't transitioned to kErrored.
  CHECK_EQ(module->GetStatus(), Module::kEvaluated);
  isolate()->CancelTerminateExecution();
}

static v8::Global<Module> async_leaf_module_global;
static v8::Global<Module> sync_leaf_module_global;
static v8::Global<Module> cycle_self_module_global;
static v8::Global<Module> cycle_one_module_global;
static v8::Global<Module> cycle_two_module_global;
MaybeLocal<Module> ResolveCallbackForIsGraphAsyncTopLevelAwait(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  CHECK_EQ(0, import_attributes->Length());
  Isolate* isolate = Isolate::GetCurrent();
  if (specifier->StrictEquals(
          String::NewFromUtf8(isolate, "./async_leaf.js").ToLocalChecked())) {
    return async_leaf_module_global.Get(isolate);
  } else if (specifier->StrictEquals(
                 String::NewFromUtf8(isolate, "./sync_leaf.js")
                     .ToLocalChecked())) {
    return sync_leaf_module_global.Get(isolate);
  } else if (specifier->StrictEquals(
                 String::NewFromUtf8(isolate, "./cycle_self.js")
                     .ToLocalChecked())) {
    return cycle_self_module_global.Get(isolate);
  } else if (specifier->StrictEquals(
                 String::NewFromUtf8(isolate, "./cycle_one.js")
                     .ToLocalChecked())) {
    return cycle_one_module_global.Get(isolate);
  } else {
    CHECK(specifier->StrictEquals(
        String::NewFromUtf8(isolate, "./cycle_two.js").ToLocalChecked()));
    return cycle_two_module_global.Get(isolate);
  }
}

TEST_F(ModuleTest, IsGraphAsyncTopLevelAwait) {
  HandleScope scope(isolate());

  {
    Local<String> source_text = NewString("await notExecuted();");
    ScriptOrigin origin = ModuleOrigin(NewString("async_leaf.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> async_leaf_module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    async_leaf_module_global.Reset(isolate(), async_leaf_module);
    CHECK(async_leaf_module
              ->InstantiateModule(context(),
                                  ResolveCallbackForIsGraphAsyncTopLevelAwait)
              .FromJust());
    CHECK(async_leaf_module->IsGraphAsync());
  }

  {
    Local<String> source_text = NewString("notExecuted();");
    ScriptOrigin origin = ModuleOrigin(NewString("sync_leaf.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> sync_leaf_module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    sync_leaf_module_global.Reset(isolate(), sync_leaf_module);
    CHECK(sync_leaf_module
              ->InstantiateModule(context(),
                                  ResolveCallbackForIsGraphAsyncTopLevelAwait)
              .FromJust());
    CHECK(!sync_leaf_module->IsGraphAsync());
  }

  {
    Local<String> source_text = NewString("import './async_leaf.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("import_async.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK(module
              ->InstantiateModule(context(),
                                  ResolveCallbackForIsGraphAsyncTopLevelAwait)
              .FromJust());
    CHECK(module->IsGraphAsync());
  }

  {
    Local<String> source_text = NewString("import './sync_leaf.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("import_sync.js"), isolate());

    ScriptCompiler::Source source(source_text, origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK(module
              ->InstantiateModule(context(),
                                  ResolveCallbackForIsGraphAsyncTopLevelAwait)
              .FromJust());
    CHECK(!module->IsGraphAsync());
  }

  {
    Local<String> source_text = NewString(
        "import './cycle_self.js'\n"
        "import './async_leaf.js'");
    ScriptOrigin origin = ModuleOrigin(NewString("cycle_self.js"), isolate());

    ScriptCompiler::Source source(source_text, origin);
    Local<Module> cycle_self_module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    cycle_self_module_global.Reset(isolate(), cycle_self_module);
    CHECK(cycle_self_module
              ->InstantiateModule(context(),
                                  ResolveCallbackForIsGraphAsyncTopLevelAwait)
              .FromJust());
    CHECK(cycle_self_module->IsGraphAsync());
  }

  {
    Local<String> source_text1 = NewString("import './cycle_two.js'");
    ScriptOrigin origin1 = ModuleOrigin(NewString("cycle_one.js"), isolate());

    ScriptCompiler::Source source1(source_text1, origin1);
    Local<Module> cycle_one_module =
        ScriptCompiler::CompileModule(isolate(), &source1).ToLocalChecked();
    cycle_one_module_global.Reset(isolate(), cycle_one_module);
    Local<String> source_text2 = NewString(
        "import './cycle_one.js'\n"
        "import './async_leaf.js'");
    ScriptOrigin origin2 = ModuleOrigin(NewString("cycle_two.js"), isolate());

    ScriptCompiler::Source source2(source_text2, origin2);
    Local<Module> cycle_two_module =
        ScriptCompiler::CompileModule(isolate(), &source2).ToLocalChecked();
    cycle_two_module_global.Reset(isolate(), cycle_two_module);
    CHECK(cycle_one_module
              ->InstantiateModule(context(),
                                  ResolveCallbackForIsGraphAsyncTopLevelAwait)
              .FromJust());
    CHECK(cycle_one_module->IsGraphAsync());
    CHECK(cycle_two_module->IsGraphAsync());
  }

  async_leaf_module_global.Reset();
  sync_leaf_module_global.Reset();
  cycle_self_module_global.Reset();
  cycle_one_module_global.Reset();
  cycle_two_module_global.Reset();
}

bool resolve_source_return_object_invoked = false;
MaybeLocal<Object> ResolveSourceReturnObject(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  Isolate* isolate = Isolate::GetCurrent();

  CHECK(!specifier.IsEmpty());
  String::Utf8Value specifier_utf8(isolate, specifier);
  CHECK_EQ(0, strcmp("my-mod", *specifier_utf8));

  CHECK_EQ(0, import_attributes->Length());

  resolve_source_return_object_invoked = true;

  return Object::New(isolate);
}

TEST_F(ModuleTest, IsGraphAsyncImportSource) {
  i::FlagScope<bool> f(&i::v8_flags.js_source_phase_imports, true);

  HandleScope scope(isolate());

  // Check that v8::Module::IsGraphAsync() returns false for source
  // phase imports.

  Local<String> url = NewString("www.google.com");
  Local<String> source_text =
      NewString("import source modSource from 'my-mod';");

  ScriptOrigin origin(url, 0, 0, false, -1, Local<v8::Value>(), false, false,
                      true);
  ScriptCompiler::Source source(source_text, origin);

  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();

  CHECK(!resolve_source_return_object_invoked);
  CHECK(module
            ->InstantiateModule(
                context(),
                [](Local<Context> context, Local<String> specifier,
                   Local<FixedArray> import_attributes,
                   Local<Module> referrer) -> MaybeLocal<Module> {
                  // There is no evaluation phase import.
                  UNREACHABLE();
                },
                ResolveSourceReturnObject)
            .IsJust());
  CHECK(resolve_source_return_object_invoked);

  // IsGraphAsync should return false
  CHECK_EQ(module->IsGraphAsync(), false);
}

// Regression test: ResetGraph must handle source phase imports that store a
// JSReceiver (not a Module) in requested_modules. Previously a DCHECK assumed
// entries were either Undefined or WasmModuleObject, which is too narrow.
TEST_F(ModuleTest, ResetGraphWithSourcePhaseImport) {
  i::FlagScope<bool> f(&i::v8_flags.js_source_phase_imports, true);

  HandleScope scope(isolate());

  // A module with both a source phase import and an evaluation phase import.
  // The evaluation phase import will fail to resolve, triggering ResetGraph
  // which must safely skip the source phase entry.
  Local<String> url = NewString("www.google.com");
  Local<String> source_text = NewString(
      "import source modSource from 'source-mod';"
      "import val from 'eval-mod';");

  ScriptOrigin origin(url, 0, 0, false, -1, Local<v8::Value>(), false, false,
                      true);
  ScriptCompiler::Source source(source_text, origin);

  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();

  // InstantiateModule should fail because the evaluation callback fails.
  // The source callback succeeds and returns a plain Object (not a Module).
  // ResetGraph then walks requested_modules which contains that plain Object.
  CHECK(module
            ->InstantiateModule(
                context(),
                [](Local<Context> context, Local<String> specifier,
                   Local<FixedArray> import_attributes,
                   Local<Module> referrer) -> MaybeLocal<Module> {
                  // Fail to resolve the evaluation phase import.
                  return {};
                },
                [](Local<Context> context, Local<String> specifier,
                   Local<FixedArray> import_attributes,
                   Local<Module> referrer) -> MaybeLocal<Object> {
                  // Return a plain Object for the source phase import.
                  return Object::New(Isolate::GetCurrent());
                })
            .IsNothing());

  // Module should be back to unlinked after the failed instantiation.
  CHECK_EQ(module->GetStatus(), Module::kUninstantiated);
}

TEST_F(ModuleTest, HasTopLevelAwait) {
  HandleScope scope(isolate());
  {
    Local<String> source_text = NewString("await notExecuted();");
    ScriptOrigin origin = ModuleOrigin(NewString("async_leaf.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> async_leaf_module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK(async_leaf_module->HasTopLevelAwait());
  }

  {
    Local<String> source_text = NewString("notExecuted();");
    ScriptOrigin origin = ModuleOrigin(NewString("sync_leaf.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> sync_leaf_module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK(!sync_leaf_module->HasTopLevelAwait());
  }
}

TEST_F(ModuleTest, AsyncEvaluatingInEvaluateEntryPoint) {
  // This test relies on v8::Module::Evaluate _not_ performing a microtask
  // checkpoint.
  isolate()->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);

  Local<String> source_text = NewString("await 0;");
  ScriptOrigin origin = ModuleOrigin(NewString("async_leaf.js"), isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> async_leaf_module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK_EQ(Module::kUninstantiated, async_leaf_module->GetStatus());
  CHECK(async_leaf_module
            ->InstantiateModule(context(),
                                CompileSpecifierAsModuleResolveCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, async_leaf_module->GetStatus());
  Local<Promise> promise1 = Local<Promise>::Cast(
      async_leaf_module->Evaluate(context()).ToLocalChecked());
  CHECK_EQ(Module::kEvaluated, async_leaf_module->GetStatus());
  Local<Promise> promise2 = Local<Promise>::Cast(
      async_leaf_module->Evaluate(context()).ToLocalChecked());
  CHECK_EQ(promise1, promise2);

  isolate()->PerformMicrotaskCheckpoint();

  CHECK_EQ(v8::Promise::kFulfilled, promise1->State());
}

// Test data for index-based module resolution
static std::vector<v8::Global<Module>> index_modules_global;

static MaybeLocal<Module> ResolveModuleByIndexCallback(
    Local<Context> context, size_t module_request_index,
    Local<Module> referrer) {
  Isolate* isolate = Isolate::GetCurrent();
  CHECK_LE(module_request_index, index_modules_global.size());
  return index_modules_global[module_request_index].Get(isolate);
}

static MaybeLocal<v8::Object> ResolveSourceByIndexUnreachableCallback(
    Local<Context> context, size_t module_request_index,
    Local<Module> referrer) {
  UNREACHABLE();
}

TEST_F(ModuleTest, ModuleInstantiationByIndex) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<Module> module;
  {
    Local<String> source_text = NewString(
        "import { x } from './dep1.js';\n"
        "export { y } from './dep2.js';\n"
        "export const z = x;\n");
    ScriptOrigin origin = ModuleOrigin(NewString("main.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());

    Local<FixedArray> module_requests = module->GetModuleRequests();
    CHECK_EQ(2, module_requests->Length());

    // Verify the requests are in expected order
    Local<ModuleRequest> module_request_0 =
        module_requests->Get(0).As<ModuleRequest>();
    CHECK(
        NewString("./dep1.js")->StrictEquals(module_request_0->GetSpecifier()));

    Local<ModuleRequest> module_request_1 =
        module_requests->Get(1).As<ModuleRequest>();
    CHECK(
        NewString("./dep2.js")->StrictEquals(module_request_1->GetSpecifier()));
  }

  // Create dependency modules to be resolved by index
  {
    Local<String> source_text = NewString("export const x = 42;");
    ScriptOrigin origin = ModuleOrigin(NewString("dep1.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> dep1 =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    index_modules_global.emplace_back(isolate(), dep1);
  }

  {
    Local<String> source_text = NewString("export const y = 24;");
    ScriptOrigin origin = ModuleOrigin(NewString("dep2.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    Local<Module> dep2 =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    index_modules_global.emplace_back(isolate(), dep2);
  }

  // Instantiate using index-based callback
  CHECK(module
            ->InstantiateModule(context(), ResolveModuleByIndexCallback,
                                ResolveSourceByIndexUnreachableCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());

  // Verify evaluation works
  MaybeLocal<Value> result = module->Evaluate(context());
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  Local<Promise> promise = Local<Promise>::Cast(result.ToLocalChecked());
  CHECK_EQ(promise->State(), v8::Promise::kFulfilled);

  CHECK(!try_catch.HasCaught());

  CHECK_EQ(42, module->GetModuleNamespace()
                   .As<v8::Object>()
                   ->Get(context(), NewString("z"))
                   .ToLocalChecked()
                   ->Int32Value(context())
                   .ToChecked());
  CHECK_EQ(24, module->GetModuleNamespace()
                   .As<v8::Object>()
                   ->Get(context(), NewString("y"))
                   .ToLocalChecked()
                   ->Int32Value(context())
                   .ToChecked());
  // Clean up
  for (auto& mod : index_modules_global) {
    mod.Reset();
  }
  index_modules_global.clear();
}

static bool resolve_module_by_index_failure_called = false;
static MaybeLocal<Module> ResolveModuleByIndexFailureCallback(
    Local<Context> context, size_t module_request_index,
    Local<Module> referrer) {
  CHECK(!resolve_module_by_index_failure_called);
  resolve_module_by_index_failure_called = true;
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  std::string message =
      "module " + std::to_string(module_request_index) + " not found";
  isolate->ThrowException(
      String::NewFromUtf8(isolate, message.c_str()).ToLocalChecked());
  return MaybeLocal<Module>();
}

TEST_F(ModuleTest, ModuleInstantiationByIndexFailure) {
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<Module> module;
  {
    Local<String> source_text = NewString(
        "import './dep1.js';\n"
        "import './dep2.js';\n"
        "import './dep3.js';");
    ScriptOrigin origin = ModuleOrigin(NewString("main.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());

    Local<FixedArray> module_requests = module->GetModuleRequests();
    CHECK_EQ(3, module_requests->Length());
  }

  // Instantiation should fail and the callback should only be called once.
  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(module
              ->InstantiateModule(context(),
                                  ResolveModuleByIndexFailureCallback,
                                  ResolveSourceByIndexUnreachableCallback)
              .IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()->StrictEquals(
        NewString("module 0 not found")));
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  }

  // Should not leak to the outer try-catch.
  CHECK(!try_catch.HasCaught());
}

static bool resolve_source_by_index_failure_called = false;
MaybeLocal<v8::Object> ResolveSourceByIndexFailureCallback(
    Local<Context> context, size_t module_request_index,
    Local<Module> referrer) {
  CHECK(!resolve_source_by_index_failure_called);
  resolve_source_by_index_failure_called = true;
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  std::string message =
      "module source " + std::to_string(module_request_index) + " not found";
  isolate->ThrowException(
      String::NewFromUtf8(isolate, message.c_str()).ToLocalChecked());
  return MaybeLocal<v8::Object>();
}

static MaybeLocal<Module> ResolveModuleByIndexUnreachableCallback(
    Local<Context> context, size_t module_request_index,
    Local<Module> referrer) {
  UNREACHABLE();
}

TEST_F(ModuleTest, ModuleInstantiationByIndexWithSourceFaliure) {
  bool prev_import_attributes = i::v8_flags.js_source_phase_imports;
  i::v8_flags.js_source_phase_imports.Set(true);
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<Module> module;
  {
    Local<String> source_text = NewString(
        "import source mod from './foo.wasm;'\n"
        "export { mod };\n");
    ScriptOrigin origin = ModuleOrigin(NewString("main.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());

    Local<FixedArray> module_requests = module->GetModuleRequests();
    CHECK_EQ(1, module_requests->Length());
  }

  // Instantiation should fail and the callback should only be called once.
  {
    v8::TryCatch inner_try_catch(isolate());
    CHECK(module
              ->InstantiateModule(context(),
                                  ResolveModuleByIndexUnreachableCallback,
                                  ResolveSourceByIndexFailureCallback)
              .IsNothing());
    CHECK(inner_try_catch.HasCaught());
    CHECK(inner_try_catch.Exception()->StrictEquals(
        NewString("module source 0 not found")));
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  }

  // Should not leak to the outer try-catch.
  CHECK(!try_catch.HasCaught());
  i::v8_flags.js_source_phase_imports.Set(prev_import_attributes);
}

#if V8_ENABLE_WEBASSEMBLY

// The bytes of a minimal WebAssembly module.
static const uint8_t kMinimalWasmModuleBytes[]{0x00, 0x61, 0x73, 0x6d,
                                               0x01, 0x00, 0x00, 0x00};

static bool resolve_source_by_index_called = false;
static v8::Global<v8::Object> wasm_module_global;
MaybeLocal<v8::Object> ResolveSourceByIndexCallback(Local<Context> context,
                                                    size_t module_request_index,
                                                    Local<Module> referrer) {
  CHECK(!resolve_source_by_index_called);
  resolve_source_by_index_called = true;
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  return wasm_module_global.Get(isolate);
}

TEST_F(ModuleTest, ModuleInstantiationByIndexWithSource) {
  bool prev_import_attributes = i::v8_flags.js_source_phase_imports;
  i::v8_flags.js_source_phase_imports.Set(true);
  HandleScope scope(isolate());
  v8::TryCatch try_catch(isolate());

  Local<Module> module;
  {
    Local<String> source_text = NewString(
        "import source mod from './foo.wasm';\n"
        "export { mod };\n");
    ScriptOrigin origin = ModuleOrigin(NewString("main.js"), isolate());
    ScriptCompiler::Source source(source_text, origin);
    module = ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK_EQ(Module::kUninstantiated, module->GetStatus());

    Local<FixedArray> module_requests = module->GetModuleRequests();
    CHECK_EQ(1, module_requests->Length());

    Local<ModuleRequest> module_request_0 =
        module_requests->Get(0).As<ModuleRequest>();
    CHECK(NewString("./foo.wasm")
              ->StrictEquals(module_request_0->GetSpecifier()));
    CHECK_EQ(v8::ModuleImportPhase::kSource, module_request_0->GetPhase());
  }

  {
    Local<v8::WasmModuleObject> wasm_module =
        v8::WasmModuleObject::Compile(isolate(), kMinimalWasmModuleBytes)
            .ToLocalChecked();
    wasm_module_global.Reset(isolate(), wasm_module);
  }

  // Instantiate using index-based callback
  CHECK(module
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback,
                                ResolveSourceByIndexCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());

  // Verify evaluation works
  MaybeLocal<Value> result = module->Evaluate(context());
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  Local<Promise> promise = Local<Promise>::Cast(result.ToLocalChecked());
  CHECK_EQ(promise->State(), v8::Promise::kFulfilled);

  CHECK(!try_catch.HasCaught());
  Local<Value> mod = module->GetModuleNamespace()
                         .As<v8::Object>()
                         ->Get(context(), NewString("mod"))
                         .ToLocalChecked();
  CHECK(mod->StrictEquals(wasm_module_global.Get(isolate())));

  i::v8_flags.js_source_phase_imports.Set(prev_import_attributes);
  wasm_module_global.Reset();
}

#endif  // V8_ENABLE_WEBASSEMBLY

TEST_F(ModuleTest, SourceTextModuleGetResourceName) {
  HandleScope scope(isolate());

  Local<String> resource_name = NewString("test-module.js");
  Local<String> source_text = NewString("export const x = 42;");
  ScriptOrigin origin = ModuleOrigin(resource_name, isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();

  // GetResourceName should work in all module states
  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  CHECK(module
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  module->Evaluate(context()).ToLocalChecked();
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));
}

TEST_F(ModuleTest, SourceTextModuleGetResourceNameNonString) {
  HandleScope scope(isolate());

  Local<Value> resource_name = v8::Undefined(isolate());
  Local<String> source_text = NewString("export const x = 42;");
  ScriptOrigin origin = ModuleOrigin(resource_name, isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();

  // GetResourceName should work in all module states
  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  CHECK(module
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  module->Evaluate(context()).ToLocalChecked();
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));
}

TEST_F(ModuleTest, SourceTextModuleGetResourceNameInError) {
  HandleScope scope(isolate());

  Local<String> resource_name = NewString("test-module.js");
  Local<String> source_text = NewString("throw new Error('module error');");
  ScriptOrigin origin = ModuleOrigin(resource_name, isolate());
  ScriptCompiler::Source source(source_text, origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();

  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  CHECK(module
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  module->Evaluate(context()).ToLocalChecked();
  CHECK_EQ(Module::kErrored, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));
}

TEST_F(ModuleTest, SyntheticModuleGetResourceName) {
  HandleScope scope(isolate());
  Local<String> resource_name = NewString("synthetic-module");
  Local<Module> module = Module::CreateSyntheticModule(
      isolate(), resource_name, {},
      [](Local<Context> context, Local<Module> module) -> MaybeLocal<Promise> {
        // Do nothing.
        Local<v8::Promise::Resolver> resolver =
            v8::Promise::Resolver::New(context).ToLocalChecked();
        resolver->Resolve(context, v8::Undefined(Isolate::GetCurrent()))
            .ToChecked();
        return resolver->GetPromise();
      });

  // GetResourceName should work in all module states
  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  CHECK(module
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  module->Evaluate(context()).ToLocalChecked();
  CHECK_EQ(Module::kEvaluated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));
}

TEST_F(ModuleTest, SyntheticModuleGetResourceNameInError) {
  HandleScope scope(isolate());
  Local<String> resource_name = NewString("synthetic-module");
  Local<Module> module = Module::CreateSyntheticModule(
      isolate(), resource_name, {},
      [](Local<Context> context, Local<Module> module) -> MaybeLocal<Promise> {
        // Throw an error.
        Isolate* isolate = Isolate::GetCurrent();
        isolate->ThrowException(
            v8::String::NewFromUtf8Literal(isolate, "synthetic module error"));
        return MaybeLocal<Promise>();
      });

  CHECK_EQ(Module::kUninstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  CHECK(module
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  CHECK_EQ(Module::kInstantiated, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));

  v8::TryCatch try_catch(isolate());
  CHECK(module->Evaluate(context()).IsEmpty());
  CHECK_EQ(Module::kErrored, module->GetStatus());
  CHECK(module->GetResourceName()->StrictEquals(resource_name));
}

int* global_use_counts = nullptr;

void MockUseCounterCallback(Isolate* isolate,
                            Isolate::UseCounterFeature feature) {
  ++global_use_counts[feature];
}

TEST_F(ModuleTest, ExportStarMissingDefaultUseCounter) {
  HandleScope scope(isolate());
  int use_counts[Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  isolate()->SetUseCounterCallback(MockUseCounterCallback);

  const int kCounter = Isolate::kModuleNamespaceMissingDefaultWithStarExport;

  auto Namespace = [&](const char* source_text) {
    ScriptOrigin origin = ModuleOrigin(NewString("file.js"), isolate());
    ScriptCompiler::Source source(NewString(source_text), origin);
    Local<Module> module =
        ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
    CHECK(module
              ->InstantiateModule(context(),
                                  CompileSpecifierAsModuleResolveCallback)
              .FromJust());
    module->Evaluate(context()).ToLocalChecked();
    return module->GetModuleNamespace()->ToObject(context()).ToLocalChecked();
  };
  auto Get = [&](Local<Object> ns, const char* name) {
    return ns->Get(context(), NewString(name)).ToLocalChecked();
  };

  Local<Object> star =
      Namespace("export * from 'export default 1; export const a = 2;';");
  CHECK(Get(star, "default")->IsUndefined());
  CHECK_EQ(1, use_counts[kCounter]);

  // Non-default export
  use_counts[kCounter] = 0;
  CHECK(Get(star, "missing")->IsUndefined());
  CHECK_EQ(0, use_counts[kCounter]);

  // Explicit default export
  use_counts[kCounter] = 0;
  Local<Object> own_default =
      Namespace("export * from 'export default 1;'; export default 2;");
  CHECK(!Get(own_default, "default")->IsUndefined());
  CHECK_EQ(0, use_counts[kCounter]);

  // No `export * from`
  use_counts[kCounter] = 0;
  Local<Object> no_star = Namespace("export const a = 1;");
  CHECK(Get(no_star, "default")->IsUndefined());
  CHECK_EQ(0, use_counts[kCounter]);

  // `export * as ns from` is not `export * from`
  use_counts[kCounter] = 0;
  Local<Object> star_as = Namespace("export * as ns from 'export default 1;';");
  CHECK(Get(star_as, "default")->IsUndefined());
  CHECK_EQ(0, use_counts[kCounter]);

  // `export {a} from` is not `export * from`
  use_counts[kCounter] = 0;
  Local<Object> indirect = Namespace("export {a} from 'export const a = 1;';");
  CHECK(Get(indirect, "default")->IsUndefined());
  CHECK_EQ(0, use_counts[kCounter]);

  // A synthetic module (e.g. a JSON module) has no `export * from`.
  use_counts[kCounter] = 0;
  Local<Module> synthetic = Module::CreateSyntheticModule(
      isolate(), NewString("synthetic"), {},
      [](Local<Context> context, Local<Module> module) -> MaybeLocal<Promise> {
        Local<v8::Promise::Resolver> resolver =
            v8::Promise::Resolver::New(context).ToLocalChecked();
        resolver->Resolve(context, v8::Undefined(Isolate::GetCurrent()))
            .ToChecked();
        return resolver->GetPromise();
      });
  CHECK(synthetic
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  synthetic->Evaluate(context()).ToLocalChecked();
  Local<Object> synthetic_ns =
      synthetic->GetModuleNamespace()->ToObject(context()).ToLocalChecked();
  CHECK(Get(synthetic_ns, "default")->IsUndefined());
  CHECK_EQ(0, use_counts[kCounter]);

  // `ns.default` access in the module code itself
  use_counts[kCounter] = 0;
  Local<Object> direct = Namespace(
      "import * as ns from 'export * from \"export default 1;\";';"
      "export const result = ns.default;");
  CHECK(Get(direct, "result")->IsUndefined());
  CHECK_EQ(1, use_counts[kCounter]);

  // Computed property access
  use_counts[kCounter] = 0;
  Local<Object> computed = Namespace(
      "import * as ns from 'export * from \"export default 1;\";';"
      "export const result = ns['defa' + 'ult'];");
  CHECK(Get(computed, "result")->IsUndefined());
  CHECK_LE(1, use_counts[kCounter]);

  // `"default" in`
  use_counts[kCounter] = 0;
  Local<Object> has = Namespace(
      "import * as ns from 'export * from \"export default 1;\";';"
      "export const result = 'default' in ns;");
  CHECK(Get(has, "result")->IsFalse());
  CHECK_LE(1, use_counts[kCounter]);

  // `"other" in`
  use_counts[kCounter] = 0;
  Local<Object> has_other = Namespace(
      "import * as ns from 'export * from \"export default 1;\";';"
      "export const result = 'missing' in ns;");
  CHECK(Get(has_other, "result")->IsFalse());
  CHECK_EQ(0, use_counts[kCounter]);

  // `"default" in` but with no `export * from`
  use_counts[kCounter] = 0;
  Local<Object> has_no_star = Namespace(
      "import * as ns from 'export const a = 1;';"
      "export const result = 'default' in ns;");
  CHECK(Get(has_no_star, "result")->IsFalse());
  CHECK_EQ(0, use_counts[kCounter]);

  // On the prototype chain
  use_counts[kCounter] = 0;
  Local<Object> proto = Namespace(
      "import * as ns from 'export * from \"export default 1;\";';"
      "export const result = Object.create(ns).default;");
  CHECK(Get(proto, "result")->IsUndefined());
  CHECK_LE(1, use_counts[kCounter]);

  global_use_counts = nullptr;
}

// Evaluating a deferred module from inside an embedder API callback must not
// leave the module's exception pending on the isolate while the top-level
// capability is rejected. V8 calls HostPromiseRejectionTracker from that
// rejection, and the host is entitled to call back into V8 -- including into
// paths that assert no exception is pending. See crbug.com/550083806.
namespace {

v8::Global<Module> deferred_throwing_dependency;

MaybeLocal<Module> ResolveDeferredThrowingDependency(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  return deferred_throwing_dependency.Get(Isolate::GetCurrent());
}

int deferred_rejections_reported = 0;

// Models what an embedder does from its rejection hook: build an Error, which
// enters a no-exception API scope and captures a stack trace over the frames
// that are still live -- here, including the API callback below.
void RecordRejectionAndBuildError(v8::PromiseRejectMessage message) {
  if (message.GetEvent() != v8::kPromiseRejectWithNoHandler) return;
  ++deferred_rejections_reported;
  Isolate* isolate = Isolate::GetCurrent();
  isolate->SetCaptureStackTraceForUncaughtExceptions(true);
  v8::Exception::Error(String::NewFromUtf8Literal(isolate, "rejected"));
}

// An API callback that stringifies its argument. Calling it leaves an
// API callback exit frame on the stack for the stack walk above to summarize.
void StringifyCallback(const v8::FunctionCallbackInfo<Value>& info) {
  Local<v8::String> unused;
  // Deliberately ignore failure: the point is that ToString evaluates the
  // deferred module, which throws.
  (void)info[0]
      ->ToString(Isolate::GetCurrent()->GetCurrentContext())
      .ToLocal(&unused);
}

}  // namespace

TEST_F(ModuleTest, DeferredModuleRejectionInsideApiCallback) {
  i::FlagScope<bool> defer_imports(&i::v8_flags.js_defer_import_eval, true);
  HandleScope scope(isolate());

  deferred_rejections_reported = 0;
  isolate()->SetPromiseRejectCallback(RecordRejectionAndBuildError);

  // Install the API callback as a global function.
  Local<v8::FunctionTemplate> tmpl =
      v8::FunctionTemplate::New(isolate(), StringifyCallback);
  CHECK(context()
            ->Global()
            ->Set(context(), NewString("stringify"),
                  tmpl->GetFunction(context()).ToLocalChecked())
            .FromJust());

  // The dependency throws a primitive, so the rejection value is not already a
  // native Error and the host hook has to fabricate one.
  ScriptOrigin dependency_origin =
      ModuleOrigin(NewString("dependency.js"), isolate());
  ScriptCompiler::Source dependency_source(NewString("throw 123;"),
                                           dependency_origin);
  Local<Module> dependency =
      ScriptCompiler::CompileModule(isolate(), &dependency_source)
          .ToLocalChecked();
  deferred_throwing_dependency.Reset(isolate(), dependency);

  ScriptOrigin origin = ModuleOrigin(NewString("test.js"), isolate());
  ScriptCompiler::Source source(
      NewString("import defer * as ns from 'dependency.js';\n"
                "globalThis.threw = false;\n"
                "try { stringify(ns); } catch (e) { globalThis.threw = e; }\n"),
      origin);
  Local<Module> module =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK(module->InstantiateModule(context(), ResolveDeferredThrowingDependency)
            .FromJust());

  {
    v8::TryCatch try_catch(isolate());
    CHECK(!module->Evaluate(context()).IsEmpty());
    CHECK(!try_catch.HasCaught());
  }

  // The rejection reached the host hook...
  CHECK_EQ(1, deferred_rejections_reported);
  // ...the deferred module ran and is errored...
  CHECK_EQ(Module::kErrored, dependency->GetStatus());
  // ...and the exception surfaced to JS through the API callback unchanged.
  Local<Value> threw =
      context()->Global()->Get(context(), NewString("threw")).ToLocalChecked();
  CHECK(threw->IsNumber());
  CHECK_EQ(123, threw.As<v8::Number>()->Value());

  deferred_throwing_dependency.Reset();
  isolate()->SetPromiseRejectCallback(nullptr);
}

static v8::Global<Module> errored_synthetic_dependency;
MaybeLocal<Module> ResolveErroredSyntheticDependency(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> import_attributes, Local<Module> referrer) {
  return errored_synthetic_dependency.Get(Isolate::GetCurrent());
}

static int synthetic_unhandled_rejections = 0;
void CountSyntheticUnhandledRejections(v8::PromiseRejectMessage message) {
  if (message.GetEvent() == v8::kPromiseRejectWithNoHandler) {
    ++synthetic_unhandled_rejections;
  } else if (message.GetEvent() == v8::kPromiseHandlerAddedAfterReject) {
    --synthetic_unhandled_rejections;
  }
}

TEST_F(ModuleTest, ErroredSyntheticModuleDependency) {
  i::FlagScope<bool> defer_imports(&i::v8_flags.js_defer_import_eval, true);
  HandleScope scope(isolate());
  synthetic_unhandled_rejections = 0;
  isolate()->SetPromiseRejectCallback(CountSyntheticUnhandledRejections);

  Local<String> export_name = NewString("x");
  Local<Module> synthetic = Module::CreateSyntheticModule(
      isolate(), NewString("errored_synthetic"), {&export_name, 1},
      [](Local<Context> context, Local<Module> module) -> MaybeLocal<Promise> {
        Isolate* isolate = Isolate::GetCurrent();
        // Re-entrantly evaluating a kEvaluating synthetic module via its
        // deferred namespace must fail ReadyForSyncExecution with a TypeError.
        {
          v8::TryCatch reentrant_catch(isolate);
          Local<v8::Object> deferred_ns =
              module->GetModuleNamespace(v8::ModuleImportPhase::kDefer)
                  .As<v8::Object>();
          CHECK(deferred_ns
                    ->Get(context, String::NewFromUtf8Literal(isolate, "x"))
                    .IsEmpty());
          CHECK(reentrant_catch.HasCaught());
        }
        isolate->ThrowException(v8::Exception::Error(
            String::NewFromUtf8Literal(isolate, "synthetic eval error")));
        return MaybeLocal<Promise>();
      });
  CHECK(synthetic
            ->InstantiateModule(context(),
                                ResolveModuleByIndexUnreachableCallback)
            .FromJust());
  {
    v8::TryCatch try_catch(isolate());
    CHECK(synthetic->Evaluate(context()).IsEmpty());
    CHECK(try_catch.HasCaught());
  }
  CHECK_EQ(Module::kErrored, synthetic->GetStatus());
  CHECK_EQ(0, synthetic_unhandled_rejections);
  errored_synthetic_dependency.Reset(isolate(), synthetic);

  ScriptOrigin origin = ModuleOrigin(NewString("importer.js"), isolate());
  ScriptCompiler::Source source(NewString("import 'errored_synthetic';\n"),
                                origin);
  Local<Module> importer =
      ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
  CHECK(
      importer->InstantiateModule(context(), ResolveErroredSyntheticDependency)
          .FromJust());

  Local<Value> eval_result = importer->Evaluate(context()).ToLocalChecked();
  Local<Promise> promise = eval_result.As<Promise>();
  CHECK_EQ(Module::kErrored, importer->GetStatus());
  CHECK_EQ(Promise::kRejected, promise->State());
  CHECK_EQ(synthetic->GetException(), importer->GetException());
  // Only the outer importer's top-level capability remains unhandled;
  // EvaluateModuleSync marks the synthetic module's capability as handled when
  // converting its rejection into a throw.
  CHECK_EQ(1, synthetic_unhandled_rejections);

  // Re-evaluating the errored synthetic module returns the cached capability
  // without materializing a second rejected promise.
  Local<Promise> synthetic_promise =
      synthetic->Evaluate(context()).ToLocalChecked().As<Promise>();
  CHECK_EQ(Promise::kRejected, synthetic_promise->State());
  CHECK_EQ(synthetic->GetException(), synthetic_promise->Result());
  CHECK_EQ(1, synthetic_unhandled_rejections);

  errored_synthetic_dependency.Reset();
  isolate()->SetPromiseRejectCallback(nullptr);
}

#if defined(V8_ENABLE_MAGLEV) || defined(V8_ENABLE_TURBOFAN)
struct DisableConcurrentRecompilation {
  i::FlagScope<bool> concurrent_recompilation{
      &i::v8_flags.concurrent_recompilation, false};
};

class SyncModuleContextSpecializationTest
    : private DisableConcurrentRecompilation,
      public v8::TestWithContext {
 protected:
  // Two modules with identical text and origin share a SharedFunctionInfo via
  // the script compilation cache, so the eval cache reuses the eval JSFunction
  // across distinct ModuleContexts. Optimizing it in the first instance must
  // not specialize it to the first ModuleContext and bypass TDZ in the second.
  void RunEvalTdzTest(const char* resource_name, i::CodeKind tier) {
    if (i::v8_flags.jitless || i::v8_flags.disable_optimizing_compilers) return;
    i::FlagScope<bool> specialize_scope(
        &i::v8_flags.always_specialize_for_script_context, true);
#ifdef V8_ENABLE_MAGLEV
    i::FlagScope<bool> maglev_scope(&i::v8_flags.maglev,
                                    tier == i::CodeKind::MAGLEV);
#endif
    i::FlagScope<bool> turbolev_scope(&i::v8_flags.turbolev, false);
#ifdef V8_ENABLE_TURBOFAN
    i::FlagScope<bool> turbofan_scope(&i::v8_flags.turbofan,
                                      tier == i::CodeKind::TURBOFAN_JS);
#endif
    i::FlagScope<int> feedback_scope(
        &i::v8_flags.invocation_count_for_feedback_allocation, 0);
    i::FlagScope<int> maglev_count_scope(
        &i::v8_flags.invocation_count_for_maglev, 5);
    i::FlagScope<int> turbofan_count_scope(
        &i::v8_flags.invocation_count_for_turbofan, 5);

    const char* kSource =
        "function readViaEval() { return eval('tdzConst'); }\n"
        "if (globalThis.phase === 1) {\n"
        "  globalThis.phase = 2;\n"
        "} else {\n"
        "  readViaEval();\n"
        "}\n"
        "const tdzConst = 42;\n"
        "if (globalThis.phase === 2) {\n"
        "  for (let i = 0; i < 20; ++i) readViaEval();\n"
        "}\n";

    HandleScope scope(isolate());
    Local<Object> global = context()->Global();
    CHECK(global->Set(context(), NewString("phase"), Int32::New(isolate(), 1))
              .FromJust());

    auto compile_and_eval = [&]() {
      ScriptOrigin origin = ModuleOrigin(NewString(resource_name), isolate());
      ScriptCompiler::Source source(NewString(kSource), origin);
      Local<Module> module =
          ScriptCompiler::CompileModule(isolate(), &source).ToLocalChecked();
      CHECK(module->InstantiateModule(context(), ResolveCallback).FromJust());
      module->Evaluate(context()).ToLocalChecked();
      return module;
    };

    Local<Module> first = compile_and_eval();
    ASSERT_EQ(Module::kEvaluated, first->GetStatus());

    Local<Module> second = compile_and_eval();
    ASSERT_EQ(Module::kErrored, second->GetStatus());
    Local<Object> exception = second->GetException().As<Object>();
    EXPECT_TRUE(exception->GetConstructorName()->StrictEquals(
        NewString("ReferenceError")));
  }
};

#ifdef V8_ENABLE_MAGLEV
TEST_F(SyncModuleContextSpecializationTest,
       EvalCacheDoesNotReuseStaleModuleContextInMaglev) {
  RunEvalTdzTest("stale-module-context-maglev.js", i::CodeKind::MAGLEV);
}
#endif

#ifdef V8_ENABLE_TURBOFAN
TEST_F(SyncModuleContextSpecializationTest,
       EvalCacheDoesNotReuseStaleModuleContextInTurboFan) {
  RunEvalTdzTest("stale-module-context-turbofan.js", i::CodeKind::TURBOFAN_JS);
}
#endif
#endif  // defined(V8_ENABLE_MAGLEV) || defined(V8_ENABLE_TURBOFAN)

}  // anonymous namespace
