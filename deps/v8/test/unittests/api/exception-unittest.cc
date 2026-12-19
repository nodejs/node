// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <sstream>

#include "include/v8-context.h"
#include "include/v8-exception.h"
#include "include/v8-function.h"
#include "include/v8-isolate.h"
#include "include/v8-json.h"
#include "include/v8-local-handle.h"
#include "include/v8-persistent-handle.h"
#include "include/v8-template.h"
#include "src/debug/debug-interface.h"
#include "src/flags/flags.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace {

class APIExceptionTest : public TestWithIsolate {
 public:
  static void CEvaluate(const v8::FunctionCallbackInfo<v8::Value>& info) {
    CHECK(i::ValidateCallbackInfo(info));
    v8::HandleScope scope(info.GetIsolate());
    TryRunJS(info.GetIsolate(),
             info[0]
                 ->ToString(info.GetIsolate()->GetCurrentContext())
                 .ToLocalChecked());
  }

  static void CCatcher(const v8::FunctionCallbackInfo<v8::Value>& info) {
    CHECK(i::ValidateCallbackInfo(info));
    if (info.Length() < 1) {
      info.GetReturnValue().Set(false);
      return;
    }
    v8::HandleScope scope(info.GetIsolate());
    v8::TryCatch try_catch(info.GetIsolate());
    MaybeLocal<Value> result =
        TryRunJS(info.GetIsolate(),
                 info[0]
                     ->ToString(info.GetIsolate()->GetCurrentContext())
                     .ToLocalChecked());
    CHECK(!try_catch.HasCaught() || result.IsEmpty());
    info.GetReturnValue().Set(try_catch.HasCaught());
  }
};

class V8_NODISCARD ScopedExposeGc {
 public:
  ScopedExposeGc() : was_exposed_(i::v8_flags.expose_gc) {
    i::v8_flags.expose_gc.Set(true);
  }
  ~ScopedExposeGc() { i::v8_flags.expose_gc.Set(was_exposed_); }

 private:
  const bool was_exposed_;
};

TEST_F(APIExceptionTest, ExceptionMessageDoesNotKeepContextAlive) {
  i::DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate()->heap());
  ScopedExposeGc expose_gc;
  Persistent<Context> weak_context;
  {
    HandleScope handle_scope(isolate());
    Local<Context> context = Context::New(isolate());
    weak_context.Reset(isolate(), context);
    weak_context.SetWeak();

    Context::Scope context_scope(context);
    TryCatch try_catch(isolate());
    isolate()->ThrowException(Undefined(isolate()));
  }
  isolate()->RequestGarbageCollectionForTesting(
      Isolate::kFullGarbageCollection);
  EXPECT_TRUE(weak_context.IsEmpty());
}

TEST_F(APIExceptionTest, TryCatchCustomException) {
  v8::HandleScope scope(isolate());
  v8::Local<Context> context = Context::New(isolate());
  v8::Context::Scope context_scope(context);
  v8::TryCatch try_catch(isolate());
  TryRunJS(
      "function CustomError() { this.a = 'b'; }"
      "(function f() { throw new CustomError(); })();");
  EXPECT_TRUE(try_catch.HasCaught());
  EXPECT_TRUE(try_catch.Exception()
                  ->ToObject(context)
                  .ToLocalChecked()
                  ->Get(context, NewString("a"))
                  .ToLocalChecked()
                  ->Equals(context, NewString("b"))
                  .FromJust());
}

struct CrossOriginJsonParseData {
  Global<Context> attacker_context;
  bool verified = false;
};

void CrossOriginJsonParseCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* data = reinterpret_cast<CrossOriginJsonParseData*>(
      info.Data().As<External>()->Value(kExternalPointerTypeTagDefault));
  Isolate* isolate = info.GetIsolate();
  HandleScope scope(isolate);
  Local<Context> attacker = data->attacker_context.Get(isolate);
  Context::Scope attacker_scope(attacker);

  // JSON::Parse syntax error without ScriptOrigin must not inherit the
  // cross-origin caller's ScriptOriginOptions (is_shared_cross_origin = true).
  TryCatch try_catch(isolate);
  try_catch.SetVerbose(true);
  EXPECT_TRUE(JSON::Parse(attacker, String::NewFromUtf8Literal(isolate, "{"))
                  .IsEmpty());
  ASSERT_TRUE(try_catch.HasCaught());
  ASSERT_FALSE(try_catch.Message().IsEmpty());
  EXPECT_FALSE(try_catch.Message()->IsSharedCrossOrigin());

  data->verified = true;
}

TEST_F(APIExceptionTest, CrossOriginJsonParseDoesNotInheritOriginOptions) {
  HandleScope scope(isolate());
  Local<Context> attacker_context = Context::New(isolate());
  Local<Context> victim_context = Context::New(isolate());
  attacker_context->SetSecurityToken(NewString("http://attacker.example"));
  victim_context->SetSecurityToken(NewString("http://victim.example"));

  CrossOriginJsonParseData data;
  data.attacker_context.Reset(isolate(), attacker_context);

  {
    Context::Scope victim_scope(victim_context);
    Local<Function> trigger =
        Function::New(
            victim_context, CrossOriginJsonParseCallback,
            External::New(isolate(), &data, kExternalPointerTypeTagDefault))
            .ToLocalChecked();
    victim_context->Global()
        ->Set(victim_context, NewString("trigger"), trigger)
        .FromJust();

    ScriptOrigin victim_origin(
        NewString("http://victim.example/callback?code=SECRET"), 0, 0,
        /*resource_is_shared_cross_origin=*/true);
    Local<Script> script =
        Script::Compile(victim_context,
                        NewString("function victimEntry() { trigger(); }\n"
                                  "victimEntry();"),
                        &victim_origin)
            .ToLocalChecked();
    script->Run(victim_context).ToLocalChecked();
  }

  EXPECT_TRUE(data.verified);
}

class TryCatchNestedTest : public TestWithIsolate {
 public:
  void TryCatchNested1Helper(int depth) {
    if (depth > 0) {
      v8::TryCatch try_catch(isolate());
      try_catch.SetVerbose(true);
      TryCatchNested1Helper(depth - 1);
      EXPECT_TRUE(try_catch.HasCaught());
      try_catch.ReThrow();
    } else {
      isolate()->ThrowException(NewString("E1"));
    }
  }

  void TryCatchNested2Helper(int depth) {
    if (depth > 0) {
      v8::TryCatch try_catch(isolate());
      try_catch.SetVerbose(true);
      TryCatchNested2Helper(depth - 1);
      EXPECT_TRUE(try_catch.HasCaught());
      try_catch.ReThrow();
    } else {
      TryRunJS("throw 'E2';");
    }
  }
};

TEST_F(TryCatchNestedTest, TryCatchNested) {
  v8::HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  v8::Context::Scope context_scope(context);

  {
    // Test nested try-catch with a native throw in the end.
    v8::TryCatch try_catch(isolate());
    TryCatchNested1Helper(5);
    EXPECT_TRUE(try_catch.HasCaught());
    EXPECT_EQ(
        0,
        strcmp(*v8::String::Utf8Value(isolate(), try_catch.Exception()), "E1"));
  }

  {
    // Test nested try-catch with a JavaScript throw in the end.
    v8::TryCatch try_catch(isolate());
    TryCatchNested2Helper(5);
    EXPECT_TRUE(try_catch.HasCaught());
    EXPECT_EQ(
        0,
        strcmp(*v8::String::Utf8Value(isolate(), try_catch.Exception()), "E2"));
  }
}

TEST_F(APIExceptionTest, TryCatchFinallyUsingTryCatchHandler) {
  v8::HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  v8::Context::Scope context_scope(context);
  v8::TryCatch try_catch(isolate());
  TryRunJS("try { throw ''; } catch (e) {}");
  EXPECT_TRUE(!try_catch.HasCaught());
  TryRunJS("try { throw ''; } finally {}");
  EXPECT_TRUE(try_catch.HasCaught());
  try_catch.Reset();
  TryRunJS(
      "(function() {"
      "try { throw ''; } finally { return; }"
      "})()");
  EXPECT_TRUE(!try_catch.HasCaught());
  TryRunJS(
      "(function()"
      "  { try { throw ''; } finally { throw 0; }"
      "})()");
  EXPECT_TRUE(try_catch.HasCaught());
}

TEST_F(APIExceptionTest, TryFinallyMessage) {
  v8::HandleScope scope(isolate());
  v8::Local<Context> context = Context::New(isolate());
  v8::Context::Scope context_scope(context);
  {
    // Test that the original error message is not lost if there is a
    // recursive call into Javascript is done in the finally block, e.g. to
    // initialize an IC. (crbug.com/129171)
    TryCatch try_catch(isolate());
    const char* trigger_ic =
        "try {                      \n"
        "  throw new Error('test'); \n"
        "} finally {                \n"
        "  var x = 0;               \n"
        "  x++;                     \n"  // Trigger an IC initialization here.
        "}                          \n";
    TryRunJS(trigger_ic);
    EXPECT_TRUE(try_catch.HasCaught());
    Local<Message> message = try_catch.Message();
    EXPECT_TRUE(!message.IsEmpty());
    EXPECT_EQ(2, message->GetLineNumber(context).FromJust());
  }

  {
    // Test that the original exception message is indeed overwritten if
    // a new error is thrown in the finally block.
    TryCatch try_catch(isolate());
    const char* throw_again =
        "try {                       \n"
        "  throw new Error('test');  \n"
        "} finally {                 \n"
        "  var x = 0;                \n"
        "  x++;                      \n"
        "  throw new Error('again'); \n"  // This is the new uncaught error.
        "}                           \n";
    TryRunJS(throw_again);
    EXPECT_TRUE(try_catch.HasCaught());
    Local<Message> message = try_catch.Message();
    EXPECT_TRUE(!message.IsEmpty());
    EXPECT_EQ(6, message->GetLineNumber(context).FromJust());
  }
}

// Test that a try-finally block doesn't shadow a try-catch block
// when setting up an external handler.
//
// BUG(271): Some of the exception propagation does not work on the
// ARM simulator because the simulator separates the C++ stack and the
// JS stack.  This test therefore fails on the simulator.  The test is
// not threaded to allow the threading tests to run on the simulator.
TEST_F(APIExceptionTest, TryCatchInTryFinally) {
  v8::HandleScope scope(isolate());
  Local<ObjectTemplate> templ = ObjectTemplate::New(isolate());
  templ->Set(isolate(), "CCatcher",
             v8::FunctionTemplate::New(isolate(), CCatcher));
  Local<Context> context = Context::New(isolate(), nullptr, templ);
  v8::Context::Scope context_scope(context);
  Local<Value> result = RunJS(
      "try {"
      "  try {"
      "    CCatcher('throw 7;');"
      "  } finally {"
      "  }"
      "} catch (e) {"
      "}");
  EXPECT_TRUE(result->IsTrue());
}

TEST_F(APIExceptionTest, TryCatchFinallyStoresMessageUsingTryCatchHandler) {
  v8::HandleScope scope(isolate());
  Local<ObjectTemplate> templ = ObjectTemplate::New(isolate());
  templ->Set(isolate(), "CEvaluate",
             v8::FunctionTemplate::New(isolate(), CEvaluate));
  Local<Context> context = Context::New(isolate(), nullptr, templ);
  v8::Context::Scope context_scope(context);
  v8::TryCatch try_catch(isolate());
  TryRunJS(
      "try {"
      "  CEvaluate('throw 1;');"
      "} finally {"
      "}");
  EXPECT_TRUE(try_catch.HasCaught());
  EXPECT_TRUE(!try_catch.Message().IsEmpty());
  String::Utf8Value exception_value(isolate(), try_catch.Exception());
  EXPECT_EQ(0, strcmp(*exception_value, "1"));
  try_catch.Reset();
  TryRunJS(
      "try {"
      "  CEvaluate('throw 1;');"
      "} finally {"
      "  throw 2;"
      "}");
  EXPECT_TRUE(try_catch.HasCaught());
  EXPECT_TRUE(!try_catch.Message().IsEmpty());
  String::Utf8Value finally_exception_value(isolate(), try_catch.Exception());
  EXPECT_EQ(0, strcmp(*finally_exception_value, "2"));
}

namespace {
void PrintStackCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  std::ostringstream out;
  v8::Message::PrintCurrentStackTrace(info.GetIsolate(), out);
  info.GetReturnValue().Set(
      v8::String::NewFromUtf8(info.GetIsolate(), out.str().c_str())
          .ToLocalChecked());
}
}  // namespace

// Regression test for https://crbug.com/575539921.
TEST_F(APIExceptionTest, HugeFunctionNameOverflow) {
  v8::HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  v8::Context::Scope context_scope(context);

  // Build a ConsString close to String::kMaxLength without flattening 512MB.
  std::string make_name =
      "'a'.repeat(" + std::to_string(v8::String::kMaxLength - 10) + ")";
  Local<String> huge_name = RunJS(make_name.c_str()).As<String>();

  // 1. Native/API JSFunction with an overflowing NativeCodeFunctionSourceString
  // ("function " + name + "() { [native code] }").
  Local<Function> api_fn =
      v8::Function::New(context, PrintStackCallback).ToLocalChecked();
  api_fn->SetName(huge_name);
  context->Global()->Set(context, NewString("apiFn"), api_fn).FromJust();

  // Function.prototype.toString throws RangeError.
  {
    v8::TryCatch try_catch(isolate());
    EXPECT_TRUE(TryRunJS("apiFn.toString()").IsEmpty());
    EXPECT_TRUE(try_catch.HasCaught());
  }

  // Object::NoSideEffectsToMaybeString falls back to "[object Function]".
  {
    v8::TryCatch try_catch(isolate());
    EXPECT_TRUE(TryRunJS("Promise.prototype.then.call(apiFn)").IsEmpty());
    EXPECT_TRUE(try_catch.HasCaught());
    String::Utf8Value msg(isolate(), try_catch.Exception());
    EXPECT_NE(nullptr, strstr(*msg, "[object Function]"));
  }

  // v8::debug::GetFunctionDescription falls back without throwing inside
  // DisallowExceptionsDebugOnly.
  Local<String> desc = v8::debug::GetFunctionDescription(api_fn);
  String::Utf8Value desc_utf8(isolate(), desc);
  EXPECT_STREQ("function () { [native code] }", *desc_utf8);

  // 2. User JSFunction in a Script whose ScriptOrigin name is huge_name, so
  // AppendEvalOrigin overflows String::kMaxLength without flattening huge_name.
  v8::ScriptOrigin origin(huge_name);
  v8::Script::Compile(
      context, NewString("function evalFn(s) { return eval(s); }"), &origin)
      .ToLocalChecked()
      ->Run(context)
      .ToLocalChecked();

  RunJS(
      "Error.prepareStackTrace = (e, frames) => frames;"
      "globalThis.frames = evalFn('new Error().stack');"
      "Error.prepareStackTrace = undefined;");

  {
    v8::TryCatch try_catch(isolate());
    EXPECT_TRUE(TryRunJS("frames[0].getEvalOrigin()").IsEmpty());
    EXPECT_TRUE(try_catch.HasCaught());
  }
  {
    v8::TryCatch try_catch(isolate());
    EXPECT_TRUE(TryRunJS("frames[0].toString()").IsEmpty());
    EXPECT_TRUE(try_catch.HasCaught());
  }
  {
    v8::TryCatch try_catch(isolate());
    EXPECT_TRUE(
        TryRunJS("Error.stackTraceLimit = 1; evalFn('new Error()').stack")
            .IsEmpty());
    EXPECT_TRUE(try_catch.HasCaught());
  }

  // v8::Message::PrintCurrentStackTrace prints "<error>" for overflowing frames
  // without crashing or tripping DisallowExceptionsDebugOnly.
  Local<String> printed = RunJS("evalFn('apiFn()')").As<String>();
  String::Utf8Value printed_utf8(isolate(), printed);
  EXPECT_NE(nullptr, strstr(*printed_utf8, "<error>"));
}

void ThrowAndGetMessageCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope scope(isolate);
  Local<Context> context = isolate->GetCurrentContext();
  Local<Function> fn = info[0].As<Function>();
  v8::TryCatch try_catch(isolate);
  EXPECT_TRUE(fn->Call(context, v8::Undefined(isolate), 0, nullptr).IsEmpty());
  EXPECT_TRUE(try_catch.HasCaught());
  Local<String> msg = try_catch.Message()->Get();
  EXPECT_TRUE(reinterpret_cast<i::Isolate*>(isolate)->has_exception());
  info.GetReturnValue().Set(msg);
}

// Regression test for https://crbug.com/586579760: formatting error messages
// while another exception is pending must not throw InvalidStringLengthError
// (which would hit DCHECK(IsTerminationException(exception())) in
// Isolate::Throw) or clear the caller's pending exception.
TEST_F(APIExceptionTest, NestedTryCatchMessageOverflow) {
  v8::HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  v8::Context::Scope context_scope(context);

  Local<Function> helper =
      v8::Function::New(context, ThrowAndGetMessageCallback).ToLocalChecked();
  context->Global()
      ->Set(context, NewString("throwAndGetMessage"), helper)
      .FromJust();

  // Build ConsStrings near String::kMaxLength without flattening 512MB.
  std::string max_str_expr =
      "'a'.repeat(" + std::to_string(v8::String::kMaxLength) + ")";
  Local<String> max_str = RunJS(max_str_expr.c_str()).As<String>();
  context->Global()->Set(context, NewString("maxStr"), max_str).FromJust();

  // 1. MessageFormatter::TryFormat overflow ("Uncaught " + maxStr).
  {
    Local<String> msg =
        RunJS("throwAndGetMessage(() => { throw maxStr; })").As<String>();
    String::Utf8Value utf8(isolate(), msg);
    EXPECT_STREQ("<error>", *utf8);
  }

  // 2. Object::NoSideEffectsToMaybeString with max-length constructor name.
  {
    Local<Function> ctor =
        v8::Function::New(context, ThrowAndGetMessageCallback).ToLocalChecked();
    ctor->SetName(max_str);
    context->Global()->Set(context, NewString("hugeCtor"), ctor).FromJust();

    Local<String> msg =
        RunJS("throwAndGetMessage(() => { throw { constructor: hugeCtor }; })")
            .As<String>();
    String::Utf8Value utf8(isolate(), msg);
    EXPECT_NE(nullptr, strstr(*utf8, "#<aaaa"));
    EXPECT_NE(nullptr, strstr(*utf8, "<...>>"));
  }

  // 3. Object::NoSideEffectsToMaybeString with bound function whose
  // JSBoundFunction::GetName ("bound " + maxStr) overflows String::kMaxLength.
  {
    Local<String> msg = RunJS(
                            "const boundCtor = hugeCtor.bind();"
                            "throwAndGetMessage(() => {"
                            "  throw { constructor: boundCtor };"
                            "})")
                            .As<String>();
    String::Utf8Value utf8(isolate(), msg);
    EXPECT_STREQ("Uncaught [object Object]", *utf8);
  }
}

TEST_F(APIExceptionTest, OpaqueScriptCallSiteDoesNotLeakFunctionOrThis) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

  ScriptOrigin shared_origin(
      NewString("http://attacker.example/page.js"), 0, 0,
      /*resource_is_shared_cross_origin=*/true, /*script_id=*/-1,
      /*source_map_url=*/Local<Value>(), /*resource_is_opaque=*/false);
  Script::Compile(
      context,
      NewString(
          "var syncResults = null;\n"
          "var fnResults = null;\n"
          "var asyncResults = null;\n"
          "var debugResults = null;\n"
          "var deepResults = null;\n"
          "var skipResults = null;\n"
          "function pageHelper(cb) { cb(); }\n"
          "function pageBelow() { pageMarker(); }\n"
          "function pageMarker() { opaqueSkipped(); }\n"
          "const pageObj = {\n"
          "  capture(kind, skipTo) {\n"
          "    const prev = Error.prepareStackTrace;\n"
          "    Error.prepareStackTrace = (e, frames) => frames.map(f => ({\n"
          "      name: f.getFunctionName(),\n"
          "      isEval: f.isEval(),\n"
          "      hasFn: f.getFunction() !== undefined,\n"
          "      hasThis: f.getThis() !== undefined,\n"
          "      hash: f.getScriptHash(),\n"
          "    }));\n"
          "    try {\n"
          "      let trace;\n"
          "      if (skipTo) {\n"
          "        const holder = {};\n"
          "        Error.captureStackTrace(holder, skipTo);\n"
          "        trace = holder.stack;\n"
          "      } else {\n"
          "        trace = new Error().stack;\n"
          "      }\n"
          "      if (kind === 'sync') syncResults = trace;\n"
          "      else if (kind === 'fn') fnResults = trace;\n"
          "      else if (kind === 'debug') debugResults = trace;\n"
          "      else if (kind === 'deep') deepResults = trace;\n"
          "      else if (kind === 'skip') skipResults = trace;\n"
          "      else asyncResults = trace;\n"
          "    } finally {\n"
          "      Error.prepareStackTrace = prev;\n"
          "    }\n"
          "  }\n"
          "};\n"),
      &shared_origin)
      .ToLocalChecked()
      ->Run(context)
      .ToLocalChecked();

  ScriptOrigin opaque_origin(
      NewString("http://victim.example/auth.js"), 0, 0,
      /*resource_is_shared_cross_origin=*/false, /*script_id=*/-1,
      /*source_map_url=*/Local<Value>(), /*resource_is_opaque=*/true);
  Script::Compile(
      context,
      NewString("const secretReceiver = {\n"
                "  syncOpaque() {\n"
                "    const SECRET = 'SYNC_TOKEN_1';\n"
                "    eval('pageObj.capture(\"sync\")');\n"
                "    return SECRET;\n"
                "  },\n"
                "  dynamicFnOpaque() {\n"
                "    const SECRET = 'FN_TOKEN_2';\n"
                "    new Function('pageObj.capture(\"fn\")')();\n"
                "    return SECRET;\n"
                "  },\n"
                "  async asyncChild() {\n"
                "    await 0;\n"
                "    pageObj.capture('async');\n"
                "  },\n"
                "  async asyncOpaque() {\n"
                "    const SECRET = 'ASYNC_TOKEN_3';\n"
                "    await this.asyncChild();\n"
                "    return SECRET;\n"
                "  }\n"
                "};\n"
                "secretReceiver.syncOpaque();\n"
                "secretReceiver.dynamicFnOpaque();\n"
                "secretReceiver.asyncOpaque();\n"
                "function opaqueSkipped() {\n"
                "  pageObj.capture('skip', pageMarker);\n"
                "}\n"
                "pageHelper.call(secretReceiver, function opaqueCb() {\n"
                "  pageObj.capture('deep');\n"
                "});\n"
                "pageBelow();\n"),
      &opaque_origin)
      .ToLocalChecked()
      ->Run(context)
      .ToLocalChecked();
  isolate()->PerformMicrotaskCheckpoint();

  // Debug-evaluate scripts are opaque but shared cross-origin.
  ScriptOrigin debug_origin(
      NewString("debug-evaluate.js"), 0, 0,
      /*resource_is_shared_cross_origin=*/true, /*script_id=*/-1,
      /*source_map_url=*/Local<Value>(), /*resource_is_opaque=*/true);
  Script::Compile(context,
                  NewString("const debugReceiver = {\n"
                            "  debugFn() { pageObj.capture('debug'); }\n"
                            "};\n"
                            "debugReceiver.debugFn();\n"),
                  &debug_origin)
      .ToLocalChecked()
      ->Run(context)
      .ToLocalChecked();

  // Control: non-opaque script frame still exposes getFunction() and getThis().
  EXPECT_TRUE(
      RunJS("syncResults[0].name === 'capture' && syncResults[0].hasFn && "
            "syncResults[0].hasThis && syncResults[0].hash !== ''")
          ->BooleanValue(isolate()));
  // Debug-evaluate frames keep getFunction() and getThis().
  EXPECT_TRUE(RunJS("debugResults.some(f => f.name === 'debugFn' && "
                    "    f.hasFn && f.hasThis)")
                  ->BooleanValue(isolate()));
  // Make sure the redaction checks below do not pass vacuously.
  EXPECT_TRUE(RunJS("syncResults.some(f => f.isEval) && "
                    "fnResults.some(f => f.isEval) && "
                    "asyncResults.some(f => f.name === 'asyncChild')")
                  ->BooleanValue(isolate()));
  // Sync method, direct eval, new Function, and suspended async frames from
  // opaque script must redact getFunction(), getThis(), and getScriptHash().
  EXPECT_TRUE(RunJS("syncResults.some(f => f.name === 'syncOpaque') && "
                    "syncResults.slice(1).every("
                    "    f => !f.hasFn && !f.hasThis && f.hash === '')")
                  ->BooleanValue(isolate()));
  EXPECT_TRUE(RunJS("fnResults.some(f => f.name === 'dynamicFnOpaque') && "
                    "fnResults.slice(1).every("
                    "    f => !f.hasFn && !f.hasThis && f.hash === '')")
                  ->BooleanValue(isolate()));
  EXPECT_TRUE(RunJS("asyncResults !== null && "
                    "asyncResults.some(f => f.name === 'asyncOpaque') && "
                    "asyncResults.filter(f => f.name !== 'capture')"
                    "    .every(f => !f.hasFn && !f.hasThis && f.hash === '')")
                  ->BooleanValue(isolate()));
  // Like strict mode frames, opaque frames also poison all deeper frames, e.g.
  // a non-opaque helper called by opaque code on a private receiver, while
  // frames above stay accessible.
  EXPECT_TRUE(RunJS("deepResults[0].name === 'capture' && "
                    "deepResults[0].hasFn && deepResults[0].hasThis && "
                    "deepResults.some(f => f.name === 'pageHelper') && "
                    "deepResults.slice(1).every(f => !f.hasFn && !f.hasThis)")
                  ->BooleanValue(isolate()));
  // Opaque frames skipped by Error.captureStackTrace still poison the visible
  // frames below them.
  EXPECT_TRUE(RunJS("skipResults[0].name === 'pageBelow' && "
                    "skipResults.every(f => !f.hasFn && !f.hasThis)")
                  ->BooleanValue(isolate()));
}

TEST_F(APIExceptionTest, OpaqueScriptFunctionsHiddenFromCallerAndArguments) {
  HandleScope scope(isolate());
  Local<Context> context = Context::New(isolate());
  Context::Scope context_scope(context);

  auto run = [&](const char* name, bool is_shared_cross_origin, bool is_opaque,
                 const char* source) {
    ScriptOrigin origin(NewString(name), 0, 0, is_shared_cross_origin,
                        /*script_id=*/-1, /*source_map_url=*/Local<Value>(),
                        is_opaque);
    Script::Compile(context, NewString(source), &origin)
        .ToLocalChecked()
        ->Run(context)
        .ToLocalChecked();
  };
  run("http://attacker.example/page.js", true, false,
      "var results = [];\n"
      "function hook(fn) {\n"
      "  results.push({caller: hook.caller, args: fn.arguments});\n"
      "}\n"
      "var outer = null;\n"
      "function pageOuter(token) { opaqueMid(); }\n"
      "function hookOuter() {\n"
      "  outer = {hookCaller: hookOuter.caller, midCaller: opaqueMid.caller,\n"
      "           outerArgs: pageOuter.arguments};\n"
      "}\n");
  run("http://attacker.example/lib.js", true, false,
      "function pageFn(token) { hook(pageFn); }\n"
      "pageFn('PAGE_TOKEN');\n");
  run("http://victim.example/auth.js", false, true,
      "function opaqueFn(token) { hook(opaqueFn); }\n"
      "opaqueFn('SECRET_TOKEN');\n"
      "function opaqueMid() { hookOuter(); }\n");
  // Debug-evaluate scripts are opaque but shared cross-origin.
  run("debug-evaluate.js", true, true,
      "function debugFn(token) { hook(debugFn); }\n"
      "debugFn('DEBUG_TOKEN');\n");
  run("http://attacker.example/run.js", true, false,
      "pageOuter('OUTER_TOKEN');\n");

  // Control: sloppy non-opaque functions expose caller and arguments.
  EXPECT_TRUE(RunJS("results[0].caller === pageFn && "
                    "results[0].args[0] === 'PAGE_TOKEN'")
                  ->BooleanValue(isolate()));
  // Sloppy opaque functions and their live arguments must stay hidden.
  EXPECT_TRUE(RunJS("results[1].caller === null && results[1].args === null")
                  ->BooleanValue(isolate()));
  // Debug-evaluate functions stay accessible.
  EXPECT_TRUE(RunJS("results[2].caller === debugFn && "
                    "results[2].args[0] === 'DEBUG_TOKEN'")
                  ->BooleanValue(isolate()));
  // Stack traversal stops at an intervening opaque frame instead of skipping
  // over it.
  EXPECT_TRUE(RunJS("outer.hookCaller === null && outer.midCaller === null && "
                    "outer.outerArgs === null")
                  ->BooleanValue(isolate()));
}

}  // namespace
}  // namespace v8
