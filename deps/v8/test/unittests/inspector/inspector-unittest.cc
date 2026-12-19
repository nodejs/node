// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <functional>
#include <memory>
#include <span>
#include <string>

#include "include/cppgc/allocation.h"
#include "include/cppgc/garbage-collected.h"
#include "include/cppgc/heap-state.h"
#include "include/cppgc/member.h"
#include "include/cppgc/persistent.h"
#include "include/v8-cppgc.h"
#include "include/v8-external.h"
#include "include/v8-function.h"
#include "include/v8-inspector.h"
#include "include/v8-json.h"
#include "include/v8-local-handle.h"
#include "include/v8-microtask-queue.h"
#include "include/v8-primitive.h"
#include "src/debug/debug-interface.h"
#include "src/heap/heap.h"
#include "src/inspector/string-util.h"
#include "src/inspector/v8-debugger.h"
#include "src/inspector/v8-inspector-impl.h"
#include "src/inspector/v8-inspector-session-impl.h"
#include "src/inspector/v8-regex.h"
#include "src/inspector/v8-runtime-agent-impl.h"
#include "src/profiler/allocation-tracker.h"
#include "src/profiler/heap-profiler.h"
#include "test/common/flag-utils.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

using v8_inspector::String16;
using v8_inspector::StringBuffer;
using v8_inspector::StringView;
using v8_inspector::toString16;
using v8_inspector::toStringView;
using v8_inspector::V8ContextInfo;
using v8_inspector::V8Inspector;
using v8_inspector::V8InspectorSession;

namespace v8 {
namespace internal {

using InspectorTest = TestWithContext;

namespace {

class NoopChannel : public V8Inspector::Channel {
 public:
  ~NoopChannel() override = default;
  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {}
  void sendNotification(std::unique_ptr<StringBuffer> message) override {}
  void flushProtocolNotifications() override {}
};

void WrapOnInterrupt(v8::Isolate* isolate, void* data) {
  const char* object_group = "";
  StringView object_group_view(reinterpret_cast<const uint8_t*>(object_group),
                               strlen(object_group));
  reinterpret_cast<V8InspectorSession*>(data)->wrapObject(
      isolate->GetCurrentContext(), v8::Null(isolate), object_group_view,
      false);
}

}  // namespace

TEST_F(InspectorTest, WrapInsideWrapOnInterrupt) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  const char* name = "";
  StringView name_view(reinterpret_cast<const uint8_t*>(name), strlen(name));
  V8ContextInfo context_info(v8_context(), 1, name_view);
  inspector->contextCreated(context_info);

  NoopChannel channel;
  const char* state = "{}";
  StringView state_view(reinterpret_cast<const uint8_t*>(state), strlen(state));
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, state_view, v8_inspector::V8Inspector::kFullyTrusted);

  const char* object_group = "";
  StringView object_group_view(reinterpret_cast<const uint8_t*>(object_group),
                               strlen(object_group));
  isolate->RequestInterrupt(&WrapOnInterrupt, session.get());
  session->wrapObject(v8_context(), v8::Null(isolate), object_group_view,
                      false);
}

using InspectorShadowRealmTest = TestShadowRealmWithContext;

namespace {

v8::MaybeLocal<v8::Context> CreateShadowRealmContext(
    v8::Local<v8::Context> initiator_context) {
  return v8::Context::New(v8::Isolate::GetCurrent());
}

// Collects every protocol response so the test can inspect the JSON.
class CollectingChannel : public V8Inspector::Channel {
 public:
  ~CollectingChannel() override = default;
  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    m_responses.push_back(toString16(message->string()));
  }
  void sendNotification(std::unique_ptr<StringBuffer> message) override {}
  void flushProtocolNotifications() override {}

  const String16& lastResponse() const { return m_responses.back(); }

 private:
  std::vector<String16> m_responses;
};

}  // namespace

// Runtime.getProperties must not invoke a getter that is a ShadowRealm wrapped
// function: such a getter runs user JavaScript in the shadow realm.
TEST_F(InspectorShadowRealmTest,
       GetPropertiesDoesNotCallWrappedFunctionGetter) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  isolate->SetHostCreateShadowRealmContextCallback(CreateShadowRealmContext);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, StringView());
  inspector->contextCreated(context_info);

  CollectingChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  // The holder is itself callable so that the wrapped getter's receiver can
  // be wrapped for the shadow realm (GetWrappedValue requires a callable or a
  // primitive).
  RunJS(
      "globalThis.realm = new ShadowRealm();"
      "realm.evaluate('globalThis.calls = 0');"
      "globalThis.obj = function holder() {};"
      "Object.defineProperty(obj, 'x', {"
      "  configurable: true, enumerable: true,"
      "  get: realm.evaluate('() => { globalThis.calls++; return 42; }')"
      "});");

  session->dispatchProtocolMessage(
      toStringView("{\"id\": 1, \"method\": \"Runtime.evaluate\", \"params\": "
                   "{\"expression\": \"obj\", \"contextId\": 1}}"));
  std::string response = channel.lastResponse().utf8();
  const char kObjectIdKey[] = "\"objectId\":\"";
  size_t object_id_start = response.find(kObjectIdKey);
  CHECK_NE(object_id_start, std::string::npos);
  object_id_start += strlen(kObjectIdKey);
  size_t object_id_end = response.find("\"", object_id_start);
  CHECK_NE(object_id_end, std::string::npos);
  std::string object_id =
      response.substr(object_id_start, object_id_end - object_id_start);

  std::string command =
      "{\"id\": 2, \"method\": \"Runtime.getProperties\", \"params\": "
      "{\"ownProperties\": true, \"objectId\": \"" +
      object_id + "\"}}";
  session->dispatchProtocolMessage(toStringView(String16(command.c_str())));

  // The property must be reported as an accessor, not as an eagerly evaluated
  // value: the inspector must not run the wrapped getter.
  CHECK_EQ(channel.lastResponse().utf8().find(
               "\"name\":\"x\",\"value\":{\"type\":\"number\",\"value\":42"),
           std::string::npos);

  // And the wrapped function must not have run.
  v8::Local<v8::Value> calls = RunJS("realm.evaluate('String(calls)')");
  v8::String::Utf8Value calls_utf8(isolate, calls);
  CHECK_EQ(std::string(*calls_utf8), std::string("0"));
}

// Runtime.getProperties still eagerly evaluates builtin getters (e.g.
// Map.prototype.size).
TEST_F(InspectorTest, GetPropertiesEagerlyEvaluatesBuiltinGetter) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, StringView());
  inspector->contextCreated(context_info);

  CollectingChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  RunJS("globalThis.map = new Map([['a', 1], ['b', 2]]);");

  session->dispatchProtocolMessage(
      toStringView("{\"id\": 1, \"method\": \"Runtime.evaluate\", \"params\": "
                   "{\"expression\": \"map\", \"contextId\": 1}}"));
  std::string response = channel.lastResponse().utf8();
  const char kObjectIdKey[] = "\"objectId\":\"";
  size_t object_id_start = response.find(kObjectIdKey);
  CHECK_NE(object_id_start, std::string::npos);
  object_id_start += strlen(kObjectIdKey);
  size_t object_id_end = response.find("\"", object_id_start);
  CHECK_NE(object_id_end, std::string::npos);
  std::string object_id =
      response.substr(object_id_start, object_id_end - object_id_start);

  std::string command =
      "{\"id\": 2, \"method\": \"Runtime.getProperties\", \"params\": "
      "{\"ownProperties\": false, \"accessorPropertiesOnly\": false, "
      "\"objectId\": \"" +
      object_id + "\"}}";
  session->dispatchProtocolMessage(toStringView(String16(command.c_str())));

  // Map.prototype.size is a builtin getter, so it must be eagerly evaluated to
  // value: 2.
  CHECK_NE(channel.lastResponse().utf8().find(
               "\"name\":\"size\",\"value\":{\"type\":\"number\",\"value\":2"),
           std::string::npos);
}

TEST_F(InspectorTest, BinaryFromBase64) {
  auto checkBinary = [](const v8_inspector::protocol::Binary& binary,
                        const std::vector<uint8_t>& values) {
    std::vector<uint8_t> binary_vector(binary.data(),
                                       binary.data() + binary.size());
    CHECK_EQ(binary_vector, values);
  };

  {
    bool success;
    auto binary = v8_inspector::protocol::Binary::fromBase64("", &success);
    CHECK(success);
    checkBinary(binary, {});
  }
  {
    bool success;
    auto binary = v8_inspector::protocol::Binary::fromBase64("YQ==", &success);
    CHECK(success);
    checkBinary(binary, {'a'});
  }
  {
    bool success;
    auto binary = v8_inspector::protocol::Binary::fromBase64("YWI=", &success);
    CHECK(success);
    checkBinary(binary, {'a', 'b'});
  }
  {
    bool success;
    auto binary = v8_inspector::protocol::Binary::fromBase64("YWJj", &success);
    CHECK(success);
    checkBinary(binary, {'a', 'b', 'c'});
  }
  {
    bool success;
    // Wrong input length:
    auto binary = v8_inspector::protocol::Binary::fromBase64("Y", &success);
    CHECK(!success);
  }
  {
    bool success;
    // Invalid space:
    auto binary = v8_inspector::protocol::Binary::fromBase64("=AAA", &success);
    CHECK(!success);
  }
  {
    bool success;
    // Invalid space in a non-final block of four:
    auto binary =
        v8_inspector::protocol::Binary::fromBase64("AAA=AAAA", &success);
    CHECK(!success);
  }
  {
    bool success;
    // Invalid invalid space in second to last position:
    auto binary = v8_inspector::protocol::Binary::fromBase64("AA=A", &success);
    CHECK(!success);
  }
  {
    bool success;
    // Invalid character:
    auto binary = v8_inspector::protocol::Binary::fromBase64(" ", &success);
    CHECK(!success);
  }
}

namespace {

class CustomPreviewChannel : public v8_inspector::V8Inspector::Channel {
 public:
  ~CustomPreviewChannel() override = default;
  void sendResponse(
      int callId,
      std::unique_ptr<v8_inspector::StringBuffer> message) override {
    responses_[callId] = v8_inspector::toString16(message->string());
  }
  void sendNotification(
      std::unique_ptr<v8_inspector::StringBuffer> message) override {}
  void flushProtocolNotifications() override {}

  std::unordered_map<int, v8_inspector::String16> responses_;
};

}  // namespace

TEST_F(InspectorTest, CrossContextCustomPreviewBody) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8::Local<v8::Context> context_a = v8_context();
  v8::Local<v8::Context> context_b = v8::Context::New(isolate);
  v8::Local<v8::String> token = NewString("same-token");
  context_a->SetSecurityToken(token);
  context_b->SetSecurityToken(token);

  {
    v8::Context::Scope scope_b(context_b);
    v8::Local<v8::Value> target_obj =
        RunJS(context_b,
              "globalThis.devtoolsFormatters = [{\n"
              "  header: (x) => x && x.isTarget ? ['span', {}, 'custom "
              "header'] : null,\n"
              "  hasBody: (x) => x && x.isTarget,\n"
              "  body: (x) => ['span', {}, 'custom body']\n"
              "}];\n"
              "({isTarget: true})");
    context_a->Global()
        ->Set(context_a, NewString("target"), target_obj)
        .ToChecked();
  }

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<v8_inspector::V8InspectorImpl> inspector(
      new v8_inspector::V8InspectorImpl(isolate, &default_client));
  const char kContextAName[] = "contextA";
  StringView name_a(reinterpret_cast<const uint8_t*>(kContextAName),
                    strlen(kContextAName));
  V8ContextInfo context_info_a(context_a, 1, name_a);
  inspector->contextCreated(context_info_a);

  const char kContextBName[] = "contextB";
  StringView name_b(reinterpret_cast<const uint8_t*>(kContextBName),
                    strlen(kContextBName));
  V8ContextInfo context_info_b(context_b, 1, name_b);
  inspector->contextCreated(context_info_b);

  CustomPreviewChannel channel;
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);

  session->dispatchProtocolMessage(
      toStringView(R"({"id": 1, "method": "Runtime.enable"})"));
  session->dispatchProtocolMessage(toStringView(
      R"({"id": 2, "method": "Runtime.setCustomObjectFormatterEnabled", "params": {"enabled": true}})"));

  session->dispatchProtocolMessage(toStringView(
      R"({"id": 3, "method": "Runtime.evaluate", "params": {"expression": "target", "contextId": 1, "generatePreview": true}})"));

  CHECK(channel.responses_.find(3) != channel.responses_.end());
  v8_inspector::String16 evaluate_response = channel.responses_[3];

  v8::Context::Scope scope_a(context_a);
  v8::Local<v8::Object> eval_json =
      v8::JSON::Parse(context_a, NewString(evaluate_response.utf8().c_str()))
          .ToLocalChecked()
          .As<v8::Object>();
  v8::Local<v8::Object> result_obj =
      eval_json->Get(context_a, NewString("result"))
          .ToLocalChecked()
          .As<v8::Object>()
          ->Get(context_a, NewString("result"))
          .ToLocalChecked()
          .As<v8::Object>();
  v8::Local<v8::String> object_id =
      result_obj->Get(context_a, NewString("objectId"))
          .ToLocalChecked()
          .As<v8::String>();
  v8::Local<v8::Object> custom_preview =
      result_obj->Get(context_a, NewString("customPreview"))
          .ToLocalChecked()
          .As<v8::Object>();
  v8::Local<v8::String> body_getter_id =
      custom_preview->Get(context_a, NewString("bodyGetterId"))
          .ToLocalChecked()
          .As<v8::String>();

  v8::String::Utf8Value object_id_utf8(isolate, object_id);
  v8::String::Utf8Value body_getter_id_utf8(isolate, body_getter_id);

  std::string call_command =
      std::string(
          R"({"id": 4, "method": "Runtime.callFunctionOn", "params": {)") +
      R"("objectId": ")" + *object_id_utf8 + R"(", )" +
      R"("functionDeclaration": "function(bodyGetter) { return bodyGetter.call(this); }", )" +
      R"("arguments": [{"objectId": ")" + *body_getter_id_utf8 + R"("}], )" +
      R"("returnByValue": true}})";

  session->dispatchProtocolMessage(
      toStringView(String16(call_command.c_str())));

  CHECK(channel.responses_.find(4) != channel.responses_.end());
  v8_inspector::String16 call_response = channel.responses_[4];
  CHECK_NE(call_response.find(v8_inspector::String16("custom body")),
           v8_inspector::String16::kNotFound);
}

TEST_F(InspectorTest, BinaryToBase64) {
  uint8_t input[] = {'a', 'b', 'c'};
  {
    auto binary = v8_inspector::protocol::Binary::fromSpan(
        std::span<const uint8_t>(input, 0));
    v8_inspector::protocol::String base64 = binary.toBase64();
    CHECK_EQ(base64.utf8(), "");
  }
  {
    auto binary = v8_inspector::protocol::Binary::fromSpan(
        std::span<const uint8_t>(input, 1));
    v8_inspector::protocol::String base64 = binary.toBase64();
    CHECK_EQ(base64.utf8(), "YQ==");
  }
  {
    auto binary = v8_inspector::protocol::Binary::fromSpan(
        std::span<const uint8_t>(input, 2));
    v8_inspector::protocol::String base64 = binary.toBase64();
    CHECK_EQ(base64.utf8(), "YWI=");
  }
  {
    auto binary = v8_inspector::protocol::Binary::fromSpan(
        std::span<const uint8_t>(input, 3));
    v8_inspector::protocol::String base64 = binary.toBase64();
    CHECK_EQ(base64.utf8(), "YWJj");
  }
}

TEST_F(InspectorTest, BinaryBase64RoundTrip) {
  std::array<uint8_t, 256> values;
  for (uint16_t b = 0x0; b <= 0xFF; ++b) values[b] = b;
  auto binary = v8_inspector::protocol::Binary::fromSpan(
      std::span<const uint8_t>(values));
  v8_inspector::protocol::String base64 = binary.toBase64();
  bool success = false;
  auto roundtrip_binary =
      v8_inspector::protocol::Binary::fromBase64(base64, &success);
  CHECK(success);
  CHECK_EQ(values.size(), roundtrip_binary.size());
  for (size_t i = 0; i < values.size(); ++i) {
    CHECK_EQ(values[i], roundtrip_binary.data()[i]);
  }
}

TEST_F(InspectorTest, NoInterruptOnGetAssociatedData) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<v8_inspector::V8InspectorImpl> inspector(
      new v8_inspector::V8InspectorImpl(isolate, &default_client));

  v8::Local<v8::Value> error = v8::Exception::Error(NewString("custom error"));
  v8::Local<v8::Name> key = NewString("key");
  v8::Local<v8::Value> value = NewString("value");
  inspector->associateExceptionData(v8_context(), error, key, value);

  struct InterruptRecorder {
    static void handler(v8::Isolate* isolate, void* data) {
      reinterpret_cast<InterruptRecorder*>(data)->WasInvoked = true;
    }

    bool WasInvoked = false;
  } recorder;

  isolate->RequestInterrupt(&InterruptRecorder::handler, &recorder);

  v8::Local<v8::Object> data =
      inspector->getAssociatedExceptionData(error).ToLocalChecked();
  CHECK(!recorder.WasInvoked);

  CHECK_EQ(data->Get(v8_context(), key).ToLocalChecked(), value);

  TryRunJS("0");
  CHECK(recorder.WasInvoked);
}

class TestChannel : public V8Inspector::Channel {
 public:
  ~TestChannel() override = default;
  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    CHECK_EQ(callId, 1);
    CHECK_NE(toString16(message->string()).find(expected_response_matcher_),
             String16::kNotFound);
  }
  void sendNotification(std::unique_ptr<StringBuffer> message) override {}
  void flushProtocolNotifications() override {}
  v8_inspector::String16 expected_response_matcher_;
};

class DeepSerializeEmbedderClient : public v8_inspector::V8InspectorClient {
 public:
  std::unique_ptr<v8_inspector::DeepSerializationResult> deepSerialize(
      v8::Local<v8::Value> v8Value, int maxDepth,
      v8::Local<v8::Object> additionalParameters) override {
    v8::Isolate* isolate = v8::Isolate::GetCurrent();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    if (v8Value->IsObject()) {
      v8::Local<v8::Object> obj = v8Value.As<v8::Object>();
      v8::Local<v8::Value> marker;
      if (obj->Get(context,
                   v8::String::NewFromUtf8Literal(isolate, "embedder_marker"))
              .ToLocal(&marker) &&
          marker->IsTrue()) {
        auto deep_val = std::make_unique<v8_inspector::DeepSerializedValue>(
            v8_inspector::StringBuffer::create(toStringView("embedder_node")),
            v8::String::NewFromUtf8Literal(isolate, "a"));
        return std::make_unique<v8_inspector::DeepSerializationResult>(
            std::move(deep_val));
      }
      if (obj->Get(context,
                   v8::String::NewFromUtf8Literal(isolate, "embedder_exceed"))
              .ToLocal(&marker) &&
          marker->IsTrue()) {
        v8::Local<v8::Array> arr = v8::Array::New(isolate, 2);
        v8::Local<v8::Array> a1 = v8::Array::New(isolate, 1);
        v8::Local<v8::Array> a2 = v8::Array::New(isolate, 10'000'000 - 3);
        CHECK(arr->Set(context, 0, a1).FromJust());
        CHECK(arr->Set(context, 1, a2).FromJust());
        auto deep_val = std::make_unique<v8_inspector::DeepSerializedValue>(
            v8_inspector::StringBuffer::create(toStringView("embedder_node")),
            arr);
        return std::make_unique<v8_inspector::DeepSerializationResult>(
            std::move(deep_val));
      }
      if (obj->Get(context,
                   v8::String::NewFromUtf8Literal(isolate, "embedder_one"))
              .ToLocal(&marker) &&
          marker->IsTrue()) {
        v8::Local<v8::Array> arr = v8::Array::New(isolate, 1);
        auto deep_val = std::make_unique<v8_inspector::DeepSerializedValue>(
            v8_inspector::StringBuffer::create(toStringView("embedder_node")),
            arr);
        return std::make_unique<v8_inspector::DeepSerializationResult>(
            std::move(deep_val));
      }
    }
    return nullptr;
  }
};

class SubtypeDescriptionClient : public v8_inspector::V8InspectorClient {
 public:
  std::unique_ptr<v8_inspector::StringBuffer> valueSubtype(
      v8::Local<v8::Value> value) override {
    if (value->IsObject() && !value->IsArray() && !value->IsMap()) {
      return v8_inspector::StringBuffer::create(toStringView("node"));
    }
    return nullptr;
  }

  std::unique_ptr<v8_inspector::StringBuffer> descriptionForValueSubtype(
      v8::Local<v8::Context>, v8::Local<v8::Value>) override {
    description_calls_++;
    return v8_inspector::StringBuffer::create(toStringView("node_desc"));
  }

  int description_calls_ = 0;
};

class OOMTestChannel : public v8_inspector::V8Inspector::Channel {
 public:
  ~OOMTestChannel() override = default;
  void sendResponse(
      int callId,
      std::unique_ptr<v8_inspector::StringBuffer> message) override {
    response_ = v8_inspector::toString16(message->string());
  }
  void sendNotification(
      std::unique_ptr<v8_inspector::StringBuffer> message) override {}
  void flushProtocolNotifications() override {}

  v8_inspector::String16 response_;
};

TEST_F(InspectorTest, RegressDeepSerializeBudget) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  DeepSerializeEmbedderClient client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  OOMTestChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  std::string command =
      "{\"id\": 1, \"method\": \"Runtime.evaluate\", \"params\": "
      "{\"expression\": "
      "\"[{embedder_marker: true}, 'x'.repeat(" +
      std::to_string(v8::String::kMaxLength) +
      ")]\", \"contextId\": 1, \"generatePreview\": false, "
      "\"serializationOptions\": "
      "{\"serialization\": \"deep\"}}}";

  session->dispatchProtocolMessage(toStringView(String16(command.c_str())));

  CHECK_NE(
      channel.response_.find(toString16(toStringView("Object is too large"))),
      String16::kNotFound);
}

TEST_F(InspectorTest, RegressDeepSerializeValuesBudget) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  DeepSerializeEmbedderClient client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  std::vector<std::string> expressions = {
      "[new Array(1), {embedder_exceed: true}]",
      "[{a: 1}, {embedder_exceed: true}]",
      "[new Map([[1, 1]]), {embedder_exceed: true}]",
      "[{embedder_one: true}, new Array(10000000)]",
  };

  for (const auto& expr : expressions) {
    OOMTestChannel channel;
    std::unique_ptr<V8InspectorSession> session =
        inspector->connect(1, &channel, toStringView("{}"),
                           v8_inspector::V8Inspector::kFullyTrusted);

    std::string command =
        "{\"id\": 1, \"method\": \"Runtime.evaluate\", \"params\": "
        "{\"expression\": \"" +
        expr +
        "\", \"contextId\": 1, \"generatePreview\": false, "
        "\"serializationOptions\": {\"serialization\": \"deep\"}}}";

    session->dispatchProtocolMessage(toStringView(String16(command.c_str())));

    CHECK_NE(
        channel.response_.find(toString16(toStringView("Object is too large"))),
        String16::kNotFound);
  }
}

TEST_F(InspectorTest, DeepSerializeDoesNotDescribeChildObjects) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  SubtypeDescriptionClient client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  OOMTestChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  std::string command =
      "{\"id\": 1, \"method\": \"Runtime.evaluate\", \"params\": "
      "{\"expression\": \"const x = {}; [x, x, {a: x}, new Map([[x, x]])]\","
      "\"contextId\": 1, \"generatePreview\": false, "
      "\"serializationOptions\": {\"serialization\": \"deep\"}}}";

  session->dispatchProtocolMessage(toStringView(String16(command.c_str())));

  CHECK_EQ(client.description_calls_, 0);
}

TEST_F(InspectorTest, NoConsoleAPIForUntrustedClient) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  TestChannel channel;
  const char kCommand[] = R"({
    "id": 1,
    "method": "Runtime.evaluate",
    "params": {
      "expression": "$0 || 42",
      "contextId": 1,
      "includeCommandLineAPI": true
    }
  })";
  std::unique_ptr<V8InspectorSession> trusted_session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);
  channel.expected_response_matcher_ = R"("value":42)";
  trusted_session->dispatchProtocolMessage(toStringView(kCommand));

  std::unique_ptr<V8InspectorSession> untrusted_session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kUntrusted);
  channel.expected_response_matcher_ = R"("className":"ReferenceError")";
  untrusted_session->dispatchProtocolMessage(toStringView(kCommand));
}

TEST_F(InspectorTest, CanHandleMalformedCborMessage) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  TestChannel channel;
  const unsigned char kCommand[] = {0xD8, 0x5A, 0x00, 0xBA, 0xDB, 0xEE, 0xF0};
  std::unique_ptr<V8InspectorSession> trusted_session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);
  channel.expected_response_matcher_ = R"("value":42)";
  trusted_session->dispatchProtocolMessage(
      StringView(kCommand, sizeof(kCommand)));
}

TEST_F(InspectorTest, Evaluate) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  TestChannel channel;
  std::unique_ptr<V8InspectorSession> trusted_session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  {
    auto result =
        trusted_session->evaluate(v8_context(), toStringView("21 + 21"));
    CHECK_EQ(
        result.type,
        v8_inspector::V8InspectorSession::EvaluateResult::ResultType::kSuccess);
    CHECK_EQ(result.value->IntegerValue(v8_context()).FromJust(), 42);
  }
  {
    auto result = trusted_session->evaluate(
        v8_context(), toStringView("throw new Error('foo')"));
    CHECK_EQ(result.type, v8_inspector::V8InspectorSession::EvaluateResult::
                              ResultType::kException);
    CHECK(result.value->IsNativeError());
  }
  {
    // Unknown context.
    v8::Local<v8::Context> ctx = v8::Context::New(v8_isolate());
    auto result = trusted_session->evaluate(ctx, toStringView("21 + 21"));
    CHECK_EQ(
        result.type,
        v8_inspector::V8InspectorSession::EvaluateResult::ResultType::kNotRun);
  }
  {
    // CommandLine API
    auto result = trusted_session->evaluate(v8_context(),
                                            toStringView("debug(console.log)"),
                                            /*includeCommandLineAPI=*/true);
    CHECK_EQ(
        result.type,
        v8_inspector::V8InspectorSession::EvaluateResult::ResultType::kSuccess);
    CHECK(result.value->IsUndefined());
  }
}

// Regression test for crbug.com/323813642.
TEST_F(InspectorTest, NoInterruptWhileBuildingConsoleMessages) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<v8_inspector::V8InspectorImpl> inspector(
      new v8_inspector::V8InspectorImpl(isolate, &default_client));
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  TestChannel channel;
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  reinterpret_cast<v8_inspector::V8InspectorSessionImpl*>(session.get())
      ->runtimeAgent()
      ->enable();

  struct InterruptRecorder {
    static void handler(v8::Isolate* isolate, void* data) {
      reinterpret_cast<InterruptRecorder*>(data)->WasInvoked = true;
    }

    bool WasInvoked = false;
  } recorder;

  isolate->RequestInterrupt(&InterruptRecorder::handler, &recorder);

  v8::Local<v8::Value> error = v8::Exception::Error(NewString("custom error"));
  inspector->exceptionThrown(v8_context(), toStringView("message"), error,
                             toStringView("detailed message"),
                             toStringView("https://example.com/script.js"), 42,
                             21, std::unique_ptr<v8_inspector::V8StackTrace>(),
                             0);

  CHECK(!recorder.WasInvoked);

  TryRunJS("0");
  CHECK(recorder.WasInvoked);
}

class UAFTriggerChannel : public V8Inspector::Channel {
 public:
  UAFTriggerChannel(v8::Isolate* isolate, V8Inspector* inspector,
                    int contextGroupId, v8::Local<v8::Context> context,
                    const std::string& targetNotification)
      : m_isolate(isolate),
        m_inspector(inspector),
        m_contextGroupId(contextGroupId),
        m_context(isolate, context),
        m_targetNotification(targetNotification) {}
  ~UAFTriggerChannel() override = default;

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {}

  void sendNotification(std::unique_ptr<StringBuffer> message) override {
    String16 message_str = toString16(message->string());
    if (message_str.find("Runtime.consoleAPICalled") != String16::kNotFound) {
      m_consoleAPICalled = true;
    }
    if (message_str.find(m_targetNotification.c_str()) != String16::kNotFound) {
      m_triggerCount++;
      m_inspector->resetContextGroup(m_contextGroupId);

      // Recreate storage using public exceptionThrown API.
      // This avoids depending on internal non-exported V8InspectorImpl methods.
      v8::HandleScope handle_scope(m_isolate);
      v8::Local<v8::Context> context = m_context.Get(m_isolate);
      v8::Context::Scope context_scope(context);

      v8::Local<v8::Value> error = v8::Exception::Error(
          v8::String::NewFromUtf8(m_isolate, "dummy").ToLocalChecked());
      const char* dummy_str = "dummy";
      StringView dummy_view(reinterpret_cast<const uint8_t*>(dummy_str),
                            strlen(dummy_str));

      m_inspector->exceptionThrown(context, dummy_view, error, dummy_view,
                                   dummy_view, 0, 0, nullptr, 0);
    }
  }

  void flushProtocolNotifications() override {}

  // triggerCount() tracks how many times the target notification was
  // intercepted. Asserting that triggerCount() == 1 in the tests serves a dual
  // purpose:
  // 1. Verifies Activation: Confirms the UAF sequence (reset and recreate)
  //    successfully ran, preventing false positives.
  // 2. Verifies Early Termination: In loop tests (Test 1 & 2), confirms that
  //    the loop successfully aborted after the first message and did not
  //    process subsequent queued messages (which would trigger a second count).
  int triggerCount() const { return m_triggerCount; }
  bool consoleAPICalled() const { return m_consoleAPICalled; }

 private:
  v8::Isolate* m_isolate;
  V8Inspector* m_inspector;
  int m_contextGroupId;
  v8::Global<v8::Context> m_context;
  std::string m_targetNotification;
  int m_triggerCount = 0;
  bool m_consoleAPICalled = false;
};

TEST_F(InspectorTest, NoUAFWhenResettingContextGroupDuringMessageReporting) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  UAFTriggerChannel channel(isolate, inspector.get(), 1, v8_context(),
                            "Runtime.consoleAPICalled");
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);

  // Log messages to accumulate them in storage while Runtime agent is disabled.
  TryRunJS("console.log(1); console.log(2);");

  // Enable Runtime agent, which will trigger reporting of accumulated messages.
  // The first message will trigger UAFTriggerChannel::sendNotification,
  // which will reset the context group and destroy the storage.
  // The loop in V8RuntimeAgentImpl::enable should safely break.
  const char kEnableCommand[] = R"({
    "id": 1,
    "method": "Runtime.enable"
  })";
  session->dispatchProtocolMessage(toStringView(kEnableCommand));

  // Verify that we only received one notification (for the first message)
  // and did not crash due to UAF on the second message.
  CHECK_EQ(channel.triggerCount(), 1);
}

TEST_F(InspectorTest,
       NoUAFWhenResettingContextGroupDuringConsoleMessageReporting) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  UAFTriggerChannel channel(isolate, inspector.get(), 1, v8_context(),
                            "Console.messageAdded");
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);

  // Log messages to accumulate them in storage while Console agent is disabled.
  TryRunJS("console.log(1); console.log(2);");

  // Enable Console agent, which will trigger reporting of accumulated messages.
  // The first message will trigger UAFTriggerChannel::sendNotification, which
  // will reset the context group and destroy the storage. The loop in
  // V8ConsoleAgentImpl::reportAllMessages should safely break.
  const char kEnableCommand[] = R"({
    "id": 1,
    "method": "Console.enable"
  })";
  session->dispatchProtocolMessage(toStringView(kEnableCommand));

  // Verify that we only received one notification (for the first message)
  // and did not crash due to UAF on the second message.
  CHECK_EQ(channel.triggerCount(), 1);
}

TEST_F(InspectorTest, NoUAFWhenResettingContextGroupDuringArgumentWrapping) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  UAFTriggerChannel channel(isolate, inspector.get(), 1, v8_context(),
                            "Debugger.paused");
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);

  // Enable Runtime and Debugger agents.
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 1,
    "method": "Runtime.enable"
  })"));
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 2,
    "method": "Debugger.enable"
  })"));

  // Run JS that overrides Error.prepareStackTrace and logs an Error object.
  // This will trigger wrapArguments -> wrapObject -> reads 'stack' ->
  // Error.prepareStackTrace -> debugger; Debugger.paused will be sent
  // synchronously during wrapping, and our channel will reset the context
  // group. reportToFrontend and addMessage should detect the changed storage
  // and abort early.
  TryRunJS(R"(
    Error.prepareStackTrace = function(error, stack) {
      debugger;
      return stack;
    };
    const err = new Error("Trigger UAF");
    console.log(err);
  )");

  // Verify that we paused once and did not crash.
  CHECK_EQ(channel.triggerCount(), 1);
  // Verify that reportToFrontend was aborted and did not send the notification.
  CHECK(!channel.consoleAPICalled());
}

TEST_F(InspectorTest, WrapObjectWithCustomPreviewNoPreview) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  UAFTriggerChannel channel(isolate, inspector.get(), 1, v8_context(),
                            "Runtime.consoleAPICalled");
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  // Enable Runtime agent.
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 1,
    "method": "Runtime.enable"
  })"));
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 2,
    "method": "Runtime.setCustomObjectFormatterEnabled",
    "params": {
      "enabled": true
    }
  })"));

  TryRunJS(R"(
    this.devtoolsFormatters = [{
      header: (x) => {
        console.log(new Error("FAILED: custom preview logic executed"));
        return ['span', {}, 'custom_preview_header'];
      },
      hasBody: (x) => false,
    }];
    this.obj = { a: 1 };
  )");

  v8::Local<v8::Value> obj = v8_context()
                                 ->Global()
                                 ->Get(v8_context(), NewString("obj"))
                                 .ToLocalChecked();

  std::unique_ptr<v8_inspector::protocol::Runtime::API::RemoteObject>
      remote_object_api =
          session->wrapObject(v8_context(), obj, toStringView("testGroup"),
                              /*generatePreview=*/false);

  CHECK(remote_object_api);
  auto* remote_object =
      static_cast<v8_inspector::protocol::Runtime::RemoteObject*>(
          remote_object_api.get());

  EXPECT_FALSE(remote_object->hasPreview());
  EXPECT_FALSE(remote_object->hasCustomPreview());
  EXPECT_EQ(channel.triggerCount(), 0);
}

namespace {

void TerminateExecutionCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetIsolate()->TerminateExecution();
}

}  // namespace

// Regression test for the dangling termination exception left behind by
// generateCustomPreview() when it runs at call depth zero without an outer
// v8::TryCatch (e.g. an embedder calling V8InspectorSession::wrapObject with
// generatePreview=true from C++).
TEST_F(InspectorTest, TerminationInCustomPreviewAtCallDepthZero) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  NoopChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 1,
    "method": "Runtime.enable"
  })"));
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 2,
    "method": "Runtime.setCustomObjectFormatterEnabled",
    "params": {"enabled": true}
  })"));

  v8::Local<v8::Function> terminate =
      v8::Function::New(v8_context(), &TerminateExecutionCallback)
          .ToLocalChecked();
  CHECK(v8_context()
            ->Global()
            ->Set(v8_context(), NewString("terminate"), terminate)
            .FromJust());

  // The custom formatter terminates execution while generateCustomPreview()
  // calls into it.
  TryRunJS(R"(
    this.devtoolsFormatters = [{
      header: (x) => { terminate(); return ['span', 'header']; },
      hasBody: (x) => false,
    }];
    this.obj = {a: 1};
  )");
  CHECK(!isolate->IsExecutionTerminating());

  v8::Local<v8::Value> obj = v8_context()
                                 ->Global()
                                 ->Get(v8_context(), NewString("obj"))
                                 .ToLocalChecked();

  // No enclosing v8::TryCatch and no JavaScript on the stack: call depth is
  // zero here.
  session->wrapObject(v8_context(), obj, toStringView("testGroup"),
                      /*generatePreview=*/true);

  // The termination must not be left pending on the isolate after the API
  // call returned at call depth zero: the next V8 API call would hit
  // DCHECK(!is_execution_terminating()) in EnterV8InternalScope.
  CHECK(!isolate->IsExecutionTerminating());
}

TEST_F(InspectorTest, MustPropagateTerminationException) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  {
    v8::TryCatch outer(isolate);
    EXPECT_FALSE(v8::debug::MustPropagateTerminationException(isolate, outer));
    {
      v8::TryCatch inner(isolate);
      EXPECT_TRUE(v8::debug::MustPropagateTerminationException(isolate, inner));
    }
  }
  {
    v8::debug::SideEffectCheckScope side_effect_scope(isolate);
    v8::TryCatch try_catch(isolate);
    EXPECT_TRUE(
        v8::debug::MustPropagateTerminationException(isolate, try_catch));
  }
  {
    v8::Isolate::SuppressMicrotaskExecutionScope suppress(isolate);
    v8::TryCatch try_catch(isolate);
    EXPECT_TRUE(
        v8::debug::MustPropagateTerminationException(isolate, try_catch));
  }
}

namespace {

class ResponseIdChannel : public V8Inspector::Channel {
 public:
  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    m_call_ids.push_back(callId);
  }
  void sendNotification(std::unique_ptr<StringBuffer> message) override {}
  void flushProtocolNotifications() override {}

  bool hasResponse(int callId) const {
    return std::find(m_call_ids.begin(), m_call_ids.end(), callId) !=
           m_call_ids.end();
  }

 private:
  std::vector<int> m_call_ids;
};

struct TerminateSessionState {
  V8InspectorSession* session;
  int next_call_id;
};

void RuntimeTerminateCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* state =
      static_cast<TerminateSessionState*>(info.Data().As<v8::External>()->Value(
          v8::kExternalPointerTypeTagDefault));
  std::string message = "{\"id\": " + std::to_string(state->next_call_id++) +
                        ", \"method\": \"Runtime.terminateExecution\"}";
  state->session->dispatchProtocolMessage(
      toStringView(String16(message.c_str())));
}

}  // namespace

// Verifies that InjectedScript::wrapObject reports (and cancels) a DevTools
// Runtime.terminateExecution request when running as the outermost TryCatch at
// call depth zero, and propagates it without canceling when nested inside an
// outer v8::TryCatch.
TEST_F(InspectorTest, RuntimeTerminateExecutionInWrapObject) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  ResponseIdChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 1,
    "method": "Runtime.enable"
  })"));
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 2,
    "method": "Runtime.setCustomObjectFormatterEnabled",
    "params": {"enabled": true}
  })"));

  TerminateSessionState state{session.get(), 3};
  v8::Local<v8::Function> terminate =
      v8::Function::New(v8_context(), &RuntimeTerminateCallback,
                        v8::External::New(isolate, &state,
                                          v8::kExternalPointerTypeTagDefault))
          .ToLocalChecked();
  CHECK(v8_context()
            ->Global()
            ->Set(v8_context(), NewString("terminateFromDevTools"), terminate)
            .FromJust());

  TryRunJS(R"(
    this.devtoolsFormatters = [{
      header: (x) => { terminateFromDevTools(); for (;;) {} },
      hasBody: (x) => false,
    }];
    this.obj = {a: 1};
  )");
  CHECK(!isolate->IsExecutionTerminating());

  v8::Local<v8::Value> obj = v8_context()
                                 ->Global()
                                 ->Get(v8_context(), NewString("obj"))
                                 .ToLocalChecked();

  // Case 1: Top-level wrapObject at call depth zero reports and cancels the
  // DevTools termination request before its TryCatch exits.
  session->wrapObject(v8_context(), obj, toStringView("testGroup"),
                      /*generatePreview=*/true);
  EXPECT_FALSE(isolate->IsExecutionTerminating());
  EXPECT_TRUE(channel.hasResponse(3));

  // Case 2: Nested inside an outer v8::TryCatch, wrapObject must propagate
  // termination instead of reporting/canceling it early.
  {
    v8::TryCatch outer(isolate);
    session->wrapObject(v8_context(), obj, toStringView("testGroup"),
                        /*generatePreview=*/true);
    EXPECT_TRUE(outer.HasTerminated());
    EXPECT_FALSE(channel.hasResponse(4));
    static_cast<v8_inspector::V8InspectorImpl*>(inspector.get())
        ->debugger()
        ->reportTermination();
    EXPECT_FALSE(outer.HasCaught());
  }
  EXPECT_FALSE(isolate->IsExecutionTerminating());
  EXPECT_TRUE(channel.hasResponse(4));
}

namespace {

class DefaultContextClient : public v8_inspector::V8InspectorClient {
 public:
  DefaultContextClient(v8::Isolate* isolate, v8::Local<v8::Context> context)
      : m_isolate(isolate), m_context(isolate, context) {}
  v8::Local<v8::Context> ensureDefaultContextInGroup(
      int contextGroupId) override {
    return m_context.Get(m_isolate);
  }

 private:
  v8::Isolate* m_isolate;
  v8::Global<v8::Context> m_context;
};

}  // namespace

TEST_F(InspectorTest, TerminateExecutionWithDetachedDefaultContext) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8::Local<v8::Context> context = v8::Context::New(isolate);
  DefaultContextClient client(isolate, context);
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  V8ContextInfo context_info(context, 1, toStringView(""));
  inspector->contextCreated(context_info);

  NoopChannel channel;
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &channel, toStringView("{}"),
                         v8_inspector::V8Inspector::kFullyTrusted);

  // 1. Detach default context while terminateExecution callback is registered.
  session->dispatchProtocolMessage(toStringView(R"({
    "id": 1,
    "method": "Runtime.terminateExecution"
  })"));
  context->DetachGlobal();
  // Destroying session and inspector should not crash when removing the
  // callback from the detached context's microtask queue.
  session.reset();
  inspector.reset();

  // 2. Calling Runtime.terminateExecution when the default context is already
  // detached.
  std::unique_ptr<V8Inspector> inspector2 =
      V8Inspector::create(isolate, &client);
  std::unique_ptr<V8InspectorSession> session2 =
      inspector2->connect(1, &channel, toStringView("{}"),
                          v8_inspector::V8Inspector::kFullyTrusted);
  session2->dispatchProtocolMessage(toStringView(R"({
    "id": 2,
    "method": "Runtime.terminateExecution"
  })"));
  session2.reset();
  inspector2.reset();
}

TEST_F(InspectorTest, TerminateExecutionWithDetachedCustomMicrotaskQueue) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  // 1. Destroying session and inspector after DetachGlobal + GC.
  {
    v8::MicrotaskQueue* microtask_queue = v8::MicrotaskQueue::New(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, MaybeLocal<ObjectTemplate>(), MaybeLocal<Value>(),
        DeserializeInternalFieldsCallback(), microtask_queue);
    DefaultContextClient client(isolate, context);
    std::unique_ptr<V8Inspector> inspector =
        V8Inspector::create(isolate, &client);
    V8ContextInfo context_info(context, 1, toStringView(""));
    inspector->contextCreated(context_info);

    NoopChannel channel;
    std::unique_ptr<V8InspectorSession> session =
        inspector->connect(1, &channel, toStringView("{}"),
                           v8_inspector::V8Inspector::kFullyTrusted);

    session->dispatchProtocolMessage(toStringView(R"({
      "id": 1,
      "method": "Runtime.terminateExecution"
    })"));
    context->DetachGlobal();
    {
      EmbedderStackStateScope stack_scope(
          i_isolate()->heap(), EmbedderStackStateOrigin::kExplicitInvocation,
          StackState::kNoHeapPointers);
      ::v8::internal::InvokeMajorGC(i_isolate(), GCFlag::kForced);
    }
    session.reset();
    inspector.reset();
  }

  // 2. Running JS to trigger reportTermination after DetachGlobal + GC.
  {
    v8::MicrotaskQueue* microtask_queue = v8::MicrotaskQueue::New(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, MaybeLocal<ObjectTemplate>(), MaybeLocal<Value>(),
        DeserializeInternalFieldsCallback(), microtask_queue);
    DefaultContextClient client(isolate, context);
    std::unique_ptr<V8Inspector> inspector =
        V8Inspector::create(isolate, &client);
    V8ContextInfo context_info(context, 1, toStringView(""));
    inspector->contextCreated(context_info);

    NoopChannel channel;
    std::unique_ptr<V8InspectorSession> session =
        inspector->connect(1, &channel, toStringView("{}"),
                           v8_inspector::V8Inspector::kFullyTrusted);

    session->dispatchProtocolMessage(toStringView(R"({
      "id": 1,
      "method": "Runtime.terminateExecution"
    })"));
    context->DetachGlobal();
    {
      EmbedderStackStateScope stack_scope(
          i_isolate()->heap(), EmbedderStackStateOrigin::kExplicitInvocation,
          StackState::kNoHeapPointers);
      ::v8::internal::InvokeMajorGC(i_isolate(), GCFlag::kForced);
    }
    TryRunJS("1");
    session.reset();
    inspector.reset();
  }
}

namespace {

// Calls into JavaScript for every Debugger.paused and Debugger.resumed
// notification, like an embedder that exposes an in-process session to JS.
class JSCallbackChannel : public V8Inspector::Channel {
 public:
  JSCallbackChannel(v8::Isolate* isolate, v8::Local<v8::Context> context,
                    v8::Local<v8::Function> callback)
      : m_isolate(isolate),
        m_context(isolate, context),
        m_callback(isolate, callback) {}
  ~JSCallbackChannel() override = default;

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {}

  void sendNotification(std::unique_ptr<StringBuffer> message) override {
    String16 message_str = toString16(message->string());
    if (message_str.find("Debugger.paused") == String16::kNotFound &&
        message_str.find("Debugger.resumed") == String16::kNotFound) {
      return;
    }
    v8::HandleScope handle_scope(m_isolate);
    v8::Local<v8::Context> context = m_context.Get(m_isolate);
    v8::Context::Scope context_scope(context);
    m_callback.Get(m_isolate)
        ->Call(context, v8::Undefined(m_isolate), 0, nullptr)
        .ToLocalChecked();
  }

  void flushProtocolNotifications() override {}

 private:
  v8::Isolate* m_isolate;
  v8::Global<v8::Context> m_context;
  v8::Global<v8::Function> m_callback;
};

void DispatchPause(const v8::FunctionCallbackInfo<v8::Value>& info) {
  static_cast<V8InspectorSession*>(
      info.Data().As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault))
      ->dispatchProtocolMessage(
          toStringView(R"({"id": 2, "method": "Debugger.pause"})"));
}

void CaptureIsTopScriptOpaque(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* inspector =
      static_cast<V8Inspector*>(info.Data().As<v8::External>()->Value(
          v8::kExternalPointerTypeTagDefault));
  std::unique_ptr<v8_inspector::V8StackTrace> stack_trace =
      inspector->captureStackTrace(/*fullStack=*/false);
  CHECK(stack_trace);
  CHECK(!stack_trace->isEmpty());
  info.GetReturnValue().Set(stack_trace->isTopScriptOpaque());
}

}  // namespace

TEST_F(InspectorTest, ChannelCanRunJSWhenPausedOnInterrupt) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  v8::Local<v8::Function> callback =
      RunJS("globalThis.notifications = 0; () => notifications++")
          .As<v8::Function>();
  JSCallbackChannel channel(isolate, v8_context(), callback);
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  session->dispatchProtocolMessage(
      toStringView(R"({"id": 1, "method": "Debugger.enable"})"));

  v8::Local<v8::Function> pause =
      v8::Function::New(v8_context(), &DispatchPause,
                        v8::External::New(isolate, session.get(),
                                          v8::kExternalPointerTypeTagDefault))
          .ToLocalChecked();
  CHECK(v8_context()
            ->Global()
            ->Set(v8_context(), NewString("pause"), pause)
            .FromJust());

  // Debugger.pause while JavaScript runs schedules the break through an API
  // interrupt, where JavaScript execution is disallowed. The loop spins until
  // it takes that interrupt on a back edge. Taken on function entry instead,
  // V8 would step in and pause at the next statement, outside the interrupt,
  // so the count is read in the same script.
  v8::Local<v8::Value> result = RunJS(
      "pause();"
      "for (let i = 0; i < 1e7 && notifications === 0; i++) {}"
      "notifications");
  CHECK_EQ(result->Int32Value(v8_context()).FromJust(), 2);
}

namespace {

class ReentrantReportTerminationChannel
    : public V8Inspector::Channel,
      public v8_inspector::V8InspectorClient {
 public:
  ReentrantReportTerminationChannel(v8::Isolate* isolate,
                                    v8::Local<v8::Context> context)
      : isolate_(isolate), context_(isolate, context) {}
  ~ReentrantReportTerminationChannel() override = default;

  void set_session(V8InspectorSession* session) { session_ = session; }

  v8::Local<v8::Context> ensureDefaultContextInGroup(int) override {
    return context_.Get(isolate_);
  }

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    if (callId == 1) {
      ++first_terminate_responses_;
      if (first_terminate_responses_ == 1) {
        session_->dispatchProtocolMessage(
            toStringView(R"({"id": 2, "method": "Debugger.enable"})"));
        session_->dispatchProtocolMessage(toStringView(
            R"({"id": 3, "method": "Runtime.evaluate", "params": {"expression": "debugger; for (;;){}"}})"));
        session_->dispatchProtocolMessage(toStringView(
            R"({"id": 5, "method": "Runtime.terminateExecution"})"));
      }
    } else if (callId == 5) {
      String16 message_str = toString16(message->string());
      if (message_str.find("\"result\":{}") != String16::kNotFound) {
        ++second_terminate_responses_;
      }
    }
  }

  void sendNotification(std::unique_ptr<StringBuffer> message) override {
    String16 message_str = toString16(message->string());
    if (message_str.find("Debugger.paused") != String16::kNotFound) {
      session_->dispatchProtocolMessage(toStringView(
          R"({"id": 4, "method": "Debugger.resume", "params": {"terminateOnResume": true}})"));
    }
  }

  void flushProtocolNotifications() override {}

  int first_terminate_responses() const { return first_terminate_responses_; }
  int second_terminate_responses() const { return second_terminate_responses_; }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Context> context_;
  V8InspectorSession* session_ = nullptr;
  int first_terminate_responses_ = 0;
  int second_terminate_responses_ = 0;
};

}  // namespace

TEST_F(InspectorTest, ReentrantReportTermination) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  ReentrantReportTerminationChannel channel(isolate, v8_context());
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &channel);
  V8ContextInfo context_info(v8_context(), 1, StringView());
  inspector->contextCreated(context_info);

  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  channel.set_session(session.get());

  session->dispatchProtocolMessage(
      toStringView(R"({"id": 1, "method": "Runtime.terminateExecution"})"));
  CHECK(TryRunJS("for (;;){}").IsEmpty());
  CHECK_EQ(1, channel.first_terminate_responses());
  CHECK_EQ(1, channel.second_terminate_responses());
}

namespace {

class DeoptOnRestartFrameChannel : public V8Inspector::Channel,
                                   public v8_inspector::V8InspectorClient {
 public:
  DeoptOnRestartFrameChannel(v8::Isolate* isolate,
                             v8::Local<v8::Context> context)
      : isolate_(isolate), context_(isolate, context) {}
  ~DeoptOnRestartFrameChannel() override = default;

  void set_session(V8InspectorSession* session) { session_ = session; }

  void DispatchRestartFrame() {
    if (!call_frame_id_.empty() && session_) {
      std::string msg =
          "{\"id\": 2, \"method\": \"Debugger.restartFrame\", \"params\": "
          "{\"callFrameId\": \"" +
          call_frame_id_ + "\", \"mode\": \"StepInto\"}}";
      StringView msg_view(reinterpret_cast<const uint8_t*>(msg.data()),
                          msg.size());
      session_->dispatchProtocolMessage(msg_view);
    }
  }

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    if (callId == 2) {
      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate_);
      CHECK(!i_isolate->debug()->IsRestartFrameScheduled());
      response_received_ = true;
    }
  }

  void sendNotification(std::unique_ptr<StringBuffer> message) override {
    StringView str_view = message->string();
    std::string message_str;
    if (str_view.is8Bit()) {
      message_str =
          std::string(reinterpret_cast<const char*>(str_view.characters8()),
                      str_view.length());
    } else {
      for (size_t i = 0; i < str_view.length(); i++) {
        message_str += static_cast<char>(str_view.characters16()[i]);
      }
    }
    if (message_str.find("Debugger.paused") != std::string::npos) {
      const char kTarget[] = "\"callFrameId\":\"";
      size_t pos = message_str.find(kTarget);
      if (pos != std::string::npos) {
        size_t start = pos + strlen(kTarget);
        size_t end = message_str.find("\"", start);
        if (end != std::string::npos) {
          call_frame_id_ = message_str.substr(start, end - start);
        }
      }
    }
  }

  void runMessageLoopOnPause(int contextGroupId) override {
    if (!restarted_ && !call_frame_id_.empty() && session_) {
      restarted_ = true;
      DispatchRestartFrame();
    }
  }

  void quitMessageLoopOnPause() override {}

  void flushProtocolNotifications() override {}

  bool response_received() const { return response_received_; }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Context> context_;
  V8InspectorSession* session_ = nullptr;
  std::string call_frame_id_;
  bool restarted_ = false;
  bool response_received_ = false;
};

}  // namespace

TEST_F(InspectorTest, ChannelCanDeoptWhenRestartingFrame) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);

  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  DeoptOnRestartFrameChannel channel(isolate, v8_context());
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &channel);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  channel.set_session(session.get());

  session->dispatchProtocolMessage(
      toStringView(R"({"id": 1, "method": "Debugger.enable"})"));

  TryRunJS(R"(
    function target() { debugger; return 42; }
  )");

  v8::Local<v8::Value> result = TryRunJS("target()").ToLocalChecked();
  CHECK_EQ(result->Int32Value(v8_context()).FromJust(), 42);
  CHECK(channel.response_received());
}

TEST_F(InspectorTest, IsTopScriptOpaque) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, toStringView(""));
  inspector->contextCreated(context_info);

  v8::Local<v8::Function> capture =
      v8::Function::New(v8_context(), &CaptureIsTopScriptOpaque,
                        v8::External::New(isolate, inspector.get(),
                                          v8::kExternalPointerTypeTagDefault))
          .ToLocalChecked();
  CHECK(v8_context()
            ->Global()
            ->Set(v8_context(), NewString("captureIsTopScriptOpaque"), capture)
            .FromJust());

  auto compile_and_run = [&](const char* source, const char* url,
                             bool is_opaque) -> v8::Local<v8::Value> {
    v8::ScriptOrigin origin(NewString(url), /*resource_line_offset=*/0,
                            /*resource_column_offset=*/0,
                            /*resource_is_shared_cross_origin=*/false,
                            /*script_id=*/-1, /*source_map_url=*/{},
                            /*resource_is_opaque=*/is_opaque);
    v8::Local<v8::Script> script =
        v8::Script::Compile(v8_context(), NewString(source), &origin)
            .ToLocalChecked();
    return script->Run(v8_context()).ToLocalChecked();
  };

  compile_and_run(
      "function nonOpaqueFn() { return captureIsTopScriptOpaque(); }"
      "function nonOpaqueEvalFn() { return eval('captureIsTopScriptOpaque()'); "
      "}",
      "https://example.com/non-opaque.js", /*is_opaque=*/false);
  compile_and_run(
      "function opaqueFn() { return captureIsTopScriptOpaque(); }"
      "function opaqueEvalFn() { return eval('captureIsTopScriptOpaque()'); }",
      "https://other.example/opaque.js", /*is_opaque=*/true);

  // Exercise both scripts (including repeated calls that hit
  // V8Debugger::symbolize()'s m_cachedStackFrames cache) and eval inside each.
  EXPECT_FALSE(compile_and_run("nonOpaqueFn()",
                               "https://example.com/caller1.js",
                               /*is_opaque=*/false)
                   ->BooleanValue(isolate));
  EXPECT_FALSE(compile_and_run("nonOpaqueFn()",
                               "https://other.example/caller2.js",
                               /*is_opaque=*/true)
                   ->BooleanValue(isolate));
  EXPECT_TRUE(compile_and_run("opaqueFn()", "https://example.com/caller3.js",
                              /*is_opaque=*/false)
                  ->BooleanValue(isolate));
  EXPECT_TRUE(compile_and_run("opaqueFn()", "https://other.example/caller4.js",
                              /*is_opaque=*/true)
                  ->BooleanValue(isolate));
  EXPECT_FALSE(compile_and_run("nonOpaqueEvalFn()",
                               "https://other.example/caller5.js",
                               /*is_opaque=*/true)
                   ->BooleanValue(isolate));
  EXPECT_TRUE(compile_and_run("opaqueEvalFn()",
                              "https://example.com/caller6.js",
                              /*is_opaque=*/false)
                  ->BooleanValue(isolate));
}

namespace {

class TerminateOnPauseChannel : public V8Inspector::Channel,
                                public v8_inspector::V8InspectorClient {
 public:
  TerminateOnPauseChannel(v8::Isolate* isolate, v8::Local<v8::Context> context)
      : isolate_(isolate), context_(isolate, context) {}
  ~TerminateOnPauseChannel() override = default;

  void set_session(V8InspectorSession* session) { session_ = session; }
  void ResetPauseState() { terminated_ = false; }

  v8::Local<v8::Context> ensureDefaultContextInGroup(
      int contextGroupId) override {
    return context_.Get(isolate_);
  }

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    String16 str16 = toString16(message->string());
    responses_[callId] = str16.utf8();
  }

  void sendNotification(std::unique_ptr<StringBuffer> message) override {}

  void runMessageLoopOnPause(int contextGroupId) override {
    if (!terminated_ && session_) {
      terminated_ = true;
      session_->dispatchProtocolMessage(toStringView(
          R"({"id": 100, "method": "Runtime.terminateExecution"})"));
      session_->dispatchProtocolMessage(
          toStringView(R"({"id": 101, "method": "Debugger.resume"})"));
    }
  }

  void quitMessageLoopOnPause() override {}
  void flushProtocolNotifications() override {}

  const std::string& response(int callId) { return responses_[callId]; }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Context> context_;
  V8InspectorSession* session_ = nullptr;
  bool terminated_ = false;
  std::map<int, std::string> responses_;
};

v8::Intercepted QueryCallback(
    v8::Local<v8::Name> property,
    const v8::PropertyCallbackInfo<v8::Integer>& info) {
  info.GetReturnValue().Set(v8::None);
  return v8::Intercepted::kYes;
}

v8::Intercepted ThrowingDescriptorCallback(
    v8::Local<v8::Name> property,
    const v8::PropertyCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> thrown_val;
  if (context->Global()
          ->Get(context, v8::String::NewFromUtf8Literal(isolate, "thrownObj"))
          .ToLocal(&thrown_val)) {
    isolate->ThrowException(thrown_val);
  }
  return v8::Intercepted::kYes;
}

void EnumeratorCallback(const v8::PropertyCallbackInfo<v8::Array>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Array> arr = v8::Array::New(isolate, 1);
  CHECK(arr->Set(context, 0, v8::String::NewFromUtf8Literal(isolate, "prop"))
            .FromJust());
  info.GetReturnValue().Set(arr);
}

}  // namespace

TEST_F(InspectorTest, GetPropertiesTerminationInAccessorPreview) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  TerminateOnPauseChannel channel(isolate, v8_context());
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &channel);
  V8ContextInfo context_info(v8_context(), 1, StringView());
  inspector->contextCreated(context_info);

  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  channel.set_session(session.get());

  session->dispatchProtocolMessage(
      toStringView(R"({"id": 1, "method": "Runtime.enable"})"));
  session->dispatchProtocolMessage(
      toStringView(R"({"id": 2, "method": "Debugger.enable"})"));

  v8::Local<v8::ObjectTemplate> tmpl = v8::ObjectTemplate::New(isolate);
  tmpl->SetHandler(v8::NamedPropertyHandlerConfiguration(
      /*getter=*/nullptr, /*setter=*/nullptr,
      /*query=*/QueryCallback,
      /*deleter=*/nullptr,
      /*enumerator=*/EnumeratorCallback,
      /*definer=*/nullptr,
      /*descriptor=*/ThrowingDescriptorCallback));
  v8::Local<v8::Object> interceptor_obj =
      tmpl->NewInstance(v8_context()).ToLocalChecked();
  CHECK(v8_context()
            ->Global()
            ->Set(v8_context(), NewString("interceptorObj"), interceptor_obj)
            .FromJust());

  RunJS(R"(
    var log = [];
    var pausing = false;
    function makeError(tag, terminate) {
      const err = new Error();
      Object.setPrototypeOf(err, {
        get name() {
          if (pausing && terminate) return 'Error';
          log.push(tag);
          if (terminate) {
            pausing = true;
            Promise.resolve().then(() => log.push('microtask'));
            debugger;
            for (;;) {}
          }
          return tag;
        },
      });
      return err;
    }
    globalThis.err1 = makeError('err1', true);
    globalThis.err2 = makeError('err2', false);

    const targetFn = () => {};
    targetFn.e = globalThis.err1;

    globalThis.getterTarget = Promise.resolve(globalThis.err2);
    Object.defineProperty(globalThis.getterTarget, 'prop', {
      get: new Proxy(targetFn, {}),
      enumerable: true,
      configurable: true,
    });

    globalThis.setterTarget = Promise.resolve(globalThis.err2);
    Object.defineProperty(globalThis.setterTarget, 'prop', {
      set: new Proxy(targetFn, {}),
      enumerable: true,
      configurable: true,
    });

    globalThis.thrownObj = { e: globalThis.err1 };

    globalThis.exceptionTarget = Promise.resolve(globalThis.err2);
    Object.setPrototypeOf(globalThis.exceptionTarget, globalThis.interceptorObj);
  )");

  struct TestCase {
    const char* expr;
    bool own_properties;
  } kTestCases[] = {
      {"globalThis.getterTarget", true},
      {"globalThis.setterTarget", true},
      {"globalThis.exceptionTarget", false},
  };

  int next_id = 3;
  for (const auto& test_case : kTestCases) {
    RunJS("log = []; pausing = false;");
    channel.ResetPauseState();

    int eval_id = next_id++;
    std::string eval_msg = "{\"id\": " + std::to_string(eval_id) +
                           ", \"method\": \"Runtime.evaluate\", \"params\": "
                           "{\"expression\": \"" +
                           std::string(test_case.expr) + "\"}}";
    StringView eval_view(reinterpret_cast<const uint8_t*>(eval_msg.data()),
                         eval_msg.size());
    session->dispatchProtocolMessage(eval_view);

    const std::string& eval_response = channel.response(eval_id);
    const char kObjectIdKey[] = "\"objectId\":\"";
    size_t start = eval_response.find(kObjectIdKey);
    CHECK_NE(start, std::string::npos);
    start += strlen(kObjectIdKey);
    size_t end = eval_response.find("\"", start);
    CHECK_NE(end, std::string::npos);
    std::string object_id = eval_response.substr(start, end - start);

    int get_props_id = next_id++;
    std::string get_props_msg =
        "{\"id\": " + std::to_string(get_props_id) +
        ", \"method\": \"Runtime.getProperties\", \"params\": "
        "{\"objectId\": \"" +
        object_id + "\", \"ownProperties\": " +
        (test_case.own_properties ? "true" : "false") +
        ", \"generatePreview\": true}}";
    StringView get_props_view(
        reinterpret_cast<const uint8_t*>(get_props_msg.data()),
        get_props_msg.size());
    session->dispatchProtocolMessage(get_props_view);

    const std::string& get_props_response = channel.response(get_props_id);
    EXPECT_NE(get_props_response.find("\"error\":"), std::string::npos);
    EXPECT_NE(
        get_props_response.find("\"message\":\"Execution was terminated\""),
        std::string::npos);
    EXPECT_EQ(get_props_response.find("\"result\":["), std::string::npos);

    v8::Local<v8::Value> log_json = RunJS("JSON.stringify(log)");
    v8::String::Utf8Value log_utf8(isolate, log_json);
    CHECK_EQ(std::string(*log_utf8), std::string("[\"err1\"]"));
  }
}

namespace {

StringView Utf8View(const std::string& str) {
  return StringView(reinterpret_cast<const uint8_t*>(str.data()), str.size());
}

std::string ViewToUtf8(v8::Isolate* isolate, const StringView& view) {
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::String> str;
  if (view.is8Bit()) {
    str = v8::String::NewFromOneByte(isolate, view.characters8(),
                                     v8::NewStringType::kNormal,
                                     static_cast<int>(view.length()))
              .ToLocalChecked();
  } else {
    str = v8::String::NewFromTwoByte(isolate, view.characters16(),
                                     v8::NewStringType::kNormal,
                                     static_cast<int>(view.length()))
              .ToLocalChecked();
  }
  v8::String::Utf8Value utf8(isolate, str);
  return std::string(*utf8, utf8.length());
}

class InstrumentationPauseClient : public v8_inspector::V8InspectorClient,
                                   public V8Inspector::Channel {
 public:
  explicit InstrumentationPauseClient(v8::Isolate* isolate)
      : isolate_(isolate) {}

  void runMessageLoopOnInstrumentationPause(int contextGroupId) override {
    entered_count_++;
    if (on_pause_) {
      auto callback = std::move(on_pause_);
      callback();
    }
  }

  void quitMessageLoopOnPause() override { quit_count_++; }

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    if (message) {
      std::string s = ViewToUtf8(isolate_, message->string());
      last_response_has_error_ = s.find("\"error\"") != std::string::npos;
    }
  }

  void sendNotification(std::unique_ptr<StringBuffer> message) override {
    if (!message) return;
    std::string s = ViewToUtf8(isolate_, message->string());
    if (s.find("Debugger.scriptParsed") == std::string::npos) return;
    const std::string key = "\"scriptId\":\"";
    size_t pos = s.find(key);
    if (pos == std::string::npos) return;
    size_t start = pos + key.size();
    size_t end = s.find('"', start);
    if (end != std::string::npos) {
      last_script_id_ = s.substr(start, end - start);
    }
  }

  void flushProtocolNotifications() override {}

  void set_on_pause(std::function<void()> callback) {
    on_pause_ = std::move(callback);
  }
  int entered_count() const { return entered_count_; }
  int quit_count() const { return quit_count_; }
  bool last_response_has_error() const { return last_response_has_error_; }
  const std::string& last_script_id() const { return last_script_id_; }

 private:
  v8::Isolate* isolate_;
  std::function<void()> on_pause_;
  int entered_count_ = 0;
  int quit_count_ = 0;
  bool last_response_has_error_ = false;
  std::string last_script_id_;
};

}  // namespace

TEST_F(InspectorTest, SteppingAndContinueToLocationExitInstrumentationPause) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8_context();

  InstrumentationPauseClient client(isolate);
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  std::unique_ptr<V8InspectorSession> session =
      inspector->connect(1, &client, StringView(), V8Inspector::kFullyTrusted,
                         V8Inspector::kNotWaitingForDebugger);
  inspector->contextCreated(V8ContextInfo(context, 1, StringView()));

  session->dispatchProtocolMessage(
      Utf8View(R"({"id":1,"method":"Runtime.enable"})"));
  session->dispatchProtocolMessage(
      Utf8View(R"({"id":2,"method":"Debugger.enable"})"));
  session->dispatchProtocolMessage(Utf8View(
      R"({"id":3,"method":"Debugger.setInstrumentationBreakpoint","params":{"instrumentation":"beforeScriptExecution"}})"));

  client.set_on_pause([&]() {
    session->dispatchProtocolMessage(
        Utf8View(R"({"id":10,"method":"Debugger.stepInto"})"));
  });
  RunJS("function f1() { return 1; } f1();");
  EXPECT_EQ(1, client.entered_count());
  EXPECT_EQ(1, client.quit_count());
  session->dispatchProtocolMessage(
      Utf8View(R"({"id":11,"method":"Debugger.resume"})"));

  client.set_on_pause([&]() {
    session->dispatchProtocolMessage(
        Utf8View(R"({"id":12,"method":"Debugger.stepOver"})"));
  });
  RunJS("function f2() { return 2; } f2();");
  EXPECT_EQ(2, client.entered_count());
  EXPECT_EQ(2, client.quit_count());
  session->dispatchProtocolMessage(
      Utf8View(R"({"id":13,"method":"Debugger.resume"})"));

  client.set_on_pause([&]() {
    session->dispatchProtocolMessage(
        Utf8View(R"({"id":14,"method":"Debugger.stepOut"})"));
  });
  RunJS("function f3() { return 3; } f3();");
  EXPECT_EQ(3, client.entered_count());
  EXPECT_EQ(3, client.quit_count());
  session->dispatchProtocolMessage(
      Utf8View(R"({"id":15,"method":"Debugger.resume"})"));

  client.set_on_pause([&]() {
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":16,"method":"Debugger.continueToLocation","params":{"location":{"scriptId":"invalid","lineNumber":0,"columnNumber":0}}})"));
    EXPECT_TRUE(client.last_response_has_error());
    EXPECT_EQ(3, client.quit_count());

    std::string cmd =
        R"({"id":17,"method":"Debugger.continueToLocation","params":{"location":{"scriptId":")" +
        client.last_script_id() + R"(","lineNumber":0,"columnNumber":14}}})";
    session->dispatchProtocolMessage(Utf8View(cmd));
    EXPECT_FALSE(client.last_response_has_error());
  });
  RunJS("function f4() { return 4; } f4();");
  EXPECT_EQ(4, client.entered_count());
  EXPECT_EQ(4, client.quit_count());
}

TEST_F(InspectorTest, DestroyInspectorBeforeNearHeapLimitInterrupt) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  V8ContextInfo context_info(v8_context(), 1, StringView());
  inspector->contextCreated(context_info);

  NoopChannel channel;
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, StringView(), v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  const uint8_t enable_message[] = R"({"id": 1, "method": "Debugger.enable"})";
  session->dispatchProtocolMessage(
      StringView(enable_message, sizeof(enable_message) - 1));

  i_isolate()->heap()->CollectAllAvailableGarbage(
      GarbageCollectionReason::kLastResort);

  session.reset();
  inspector.reset();

  constexpr size_t kDebuggerSize = sizeof(v8_inspector::V8Debugger);
  std::vector<std::unique_ptr<uint8_t[]>> allocations;
  for (int i = 0; i < 8; ++i) {
    auto buf = std::make_unique<uint8_t[]>(kDebuggerSize);
    std::memset(buf.get(), 0x01, kDebuggerSize);
    allocations.push_back(std::move(buf));
  }

  RunJS("1");

  for (const auto& buf : allocations) {
    for (size_t i = 0; i < kDebuggerSize; ++i) {
      CHECK_EQ(buf[i], 0x01);
    }
  }
}

TEST_F(InspectorTest, BareContextAndRegexUnderDisallowJavascriptWithExposeGc) {
  FlagScope<bool> expose_gc_scope(&v8_flags.expose_gc, true);
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8_context();

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &default_client);
  inspector->contextCreated(V8ContextInfo(context, 1, StringView()));

  v8::Local<v8::Value> error = v8::Exception::Error(NewString("boom"));
  v8::Local<v8::String> meta_key = NewString("meta");
  v8::Local<v8::String> meta_value = NewString("details");

  v8::Isolate::DisallowJavascriptExecutionScope no_js(
      isolate, v8::Isolate::DisallowJavascriptExecutionScope::CRASH_ON_FAILURE);

  auto* inspector_impl =
      static_cast<v8_inspector::V8InspectorImpl*>(inspector.get());
  v8_inspector::V8Regex regex(inspector_impl, String16("(test-loop)\\.js$"),
                              /*caseSensitive=*/true);
  EXPECT_TRUE(regex.errorMessage().isEmpty());

  int match_length = 0;
  EXPECT_EQ(10,
            regex.match(String16("https://a/test-loop.js"), 0, &match_length));
  EXPECT_EQ(12, match_length);
  EXPECT_EQ(-1, regex.match(String16("https://a/other.js"), 0, &match_length));
  EXPECT_EQ(0, match_length);

  EXPECT_TRUE(
      inspector->associateExceptionData(context, error, meta_key, meta_value));
}

class InspectorPromiseCollectionTest : public TestWithHeapInternalsAndContext {
 protected:
  void CollectGarbageWithoutStack() {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeAtomicMajorGC();
    if (v8::CppHeap* cpp_heap = v8_isolate()->GetCppHeap()) {
      cpp_heap->FinishSweepingForTesting();
    }
  }
};

namespace {

class OilpanChild final : public cppgc::GarbageCollected<OilpanChild> {
 public:
  explicit OilpanChild(std::shared_ptr<bool> destroyed)
      : destroyed_(std::move(destroyed)) {}
  ~OilpanChild() { *destroyed_ = true; }
  void Trace(cppgc::Visitor*) const {}

 private:
  std::shared_ptr<bool> destroyed_;
};

class OilpanHolder final : public cppgc::GarbageCollected<OilpanHolder> {
 public:
  void SetChild(OilpanChild* child) { child_ = child; }
  OilpanChild* child() const { return child_.Get(); }
  void Trace(cppgc::Visitor* visitor) const { visitor->Trace(child_); }

 private:
  cppgc::Member<OilpanChild> child_;
};

class CallbackChannel : public V8Inspector::Channel {
 public:
  explicit CallbackChannel(
      std::function<void(int, const std::string&)> on_response = {})
      : on_response_(std::move(on_response)) {}
  ~CallbackChannel() override = default;

  void sendResponse(int callId,
                    std::unique_ptr<StringBuffer> message) override {
    std::string response = toString16(message->string()).utf8();
    responses_[callId].push_back(response);
    if (on_response_) on_response_(callId, response);
  }
  void sendNotification(std::unique_ptr<StringBuffer> message) override {}
  void flushProtocolNotifications() override {}

  const std::vector<std::string>& responsesFor(int callId) {
    return responses_[callId];
  }

 private:
  std::function<void(int, const std::string&)> on_response_;
  std::unordered_map<int, std::vector<std::string>> responses_;
};

}  // namespace

TEST_F(InspectorPromiseCollectionTest,
       CollectedPromiseResponseDeferredOutOfGC) {
  v8::Isolate* isolate = v8_isolate();
  v8::CppHeap* cpp_heap = isolate->GetCppHeap();
  ASSERT_NE(cpp_heap, nullptr);

  auto child_destroyed = std::make_shared<bool>(false);
  cppgc::Persistent<OilpanHolder> holder =
      cppgc::MakeGarbageCollected<OilpanHolder>(
          cpp_heap->GetAllocationHandle());

  bool saw_eval_response = false;
  CallbackChannel channel([&](int call_id, const std::string& response) {
    if (call_id != 1) return;
    saw_eval_response = true;
    EXPECT_EQ(Heap::NOT_IN_GC, i_isolate()->heap()->gc_state());
    EXPECT_FALSE(
        cppgc::subtle::HeapState::IsInAtomicPause(cpp_heap->GetHeapHandle()));
    // Allocating an Oilpan object and storing it in a live object must survive
    // the GC cycle rather than being swept as unmarked.
    holder->SetChild(cppgc::MakeGarbageCollected<OilpanChild>(
        cpp_heap->GetAllocationHandle(), child_destroyed));
  });

  v8_inspector::V8InspectorClient client;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  inspector->contextCreated(V8ContextInfo(v8_context(), 1, StringView()));
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), V8Inspector::kFullyTrusted);

  {
    v8::HandleScope inner_scope(isolate);
    session->dispatchProtocolMessage(Utf8View(
        R"json({"id":1,"method":"Runtime.evaluate","params":{"expression":"await new Promise(() => {})","replMode":true,"objectGroup":"console","contextId":1}})json"));
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":2,"method":"Runtime.releaseObjectGroup","params":{"objectGroup":"console"}})"));
  }
  ASSERT_FALSE(saw_eval_response);

  CollectGarbageWithoutStack();
  // The response must not be sent synchronously inside the GC pause.
  EXPECT_FALSE(saw_eval_response);

  EmptyMessageQueues();
  EXPECT_TRUE(saw_eval_response);
  ASSERT_EQ(1u, channel.responsesFor(1).size());
  EXPECT_NE(channel.responsesFor(1)[0].find("Promise was collected"),
            std::string::npos)
      << channel.responsesFor(1)[0];
  EXPECT_NE(holder->child(), nullptr);
  EXPECT_FALSE(*child_destroyed);

  // Confirm the newly allocated Oilpan object survives a subsequent GC and is
  // collected only once unreachable.
  CollectGarbageWithoutStack();
  EXPECT_FALSE(*child_destroyed);
  holder.Clear();
  CollectGarbageWithoutStack();
  EXPECT_TRUE(*child_destroyed);
}

TEST_F(InspectorPromiseCollectionTest,
       CollectedPromiseTaskAfterInspectorDestroyAndRecreate) {
  v8::Isolate* isolate = v8_isolate();
  v8_inspector::V8InspectorClient client;

  {
    CallbackChannel channel1;
    std::unique_ptr<V8Inspector> inspector1 =
        V8Inspector::create(isolate, &client);
    inspector1->contextCreated(V8ContextInfo(v8_context(), 1, StringView()));
    std::unique_ptr<V8InspectorSession> session1 = inspector1->connect(
        1, &channel1, toStringView("{}"), V8Inspector::kFullyTrusted);

    {
      v8::HandleScope inner_scope(isolate);
      session1->dispatchProtocolMessage(Utf8View(
          R"json({"id":1,"method":"Runtime.evaluate","params":{"expression":"await new Promise(() => {})","replMode":true,"objectGroup":"console","contextId":1}})json"));
      session1->dispatchProtocolMessage(Utf8View(
          R"({"id":2,"method":"Runtime.releaseObjectGroup","params":{"objectGroup":"console"}})"));
    }
    ASSERT_TRUE(channel1.responsesFor(1).empty());

    CollectGarbageWithoutStack();
    // Destroy session1 and inspector1 before pumping the queued task.
  }

  // Recreate a new inspector on the same isolate; its PromiseHandlerTracker
  // starts handler IDs from 1 again.
  CallbackChannel channel2;
  std::unique_ptr<V8Inspector> inspector2 =
      V8Inspector::create(isolate, &client);
  inspector2->contextCreated(V8ContextInfo(v8_context(), 1, StringView()));
  std::unique_ptr<V8InspectorSession> session2 = inspector2->connect(
      1, &channel2, toStringView("{}"), V8Inspector::kFullyTrusted);

  {
    v8::HandleScope inner_scope(isolate);
    session2->dispatchProtocolMessage(Utf8View(
        R"({"id":10,"method":"Runtime.evaluate","params":{"expression":"await new Promise(r => globalThis.resolve2 = r); 42","replMode":true,"contextId":1}})"));
  }
  ASSERT_TRUE(channel2.responsesFor(10).empty());

  // Pumping the stale task from inspector1 must neither UAF nor discard
  // inspector2's handler with matching ID 1.
  EmptyMessageQueues();
  EXPECT_TRUE(channel2.responsesFor(10).empty());

  {
    v8::HandleScope inner_scope(isolate);
    RunJS("globalThis.resolve2();");
    isolate->PerformMicrotaskCheckpoint();
  }
  ASSERT_EQ(1u, channel2.responsesFor(10).size());
  EXPECT_NE(channel2.responsesFor(10)[0].find("\"value\":42"),
            std::string::npos);
}

TEST_F(InspectorPromiseCollectionTest, CollectedPromiseAndContextInSameGC) {
  v8::Isolate* isolate = v8_isolate();
  v8_inspector::V8InspectorClient client;
  CallbackChannel channel;

  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), V8Inspector::kFullyTrusted);

  {
    v8::HandleScope inner_scope(isolate);
    v8::Local<v8::Context> temp_context = v8::Context::New(isolate);
    inspector->contextCreated(V8ContextInfo(temp_context, 1, StringView()));
    session->dispatchProtocolMessage(Utf8View(
        R"json({"id":1,"method":"Runtime.evaluate","params":{"expression":"await new Promise(() => {})","replMode":true,"objectGroup":"console","contextId":1}})json"));
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":2,"method":"Runtime.releaseObjectGroup","params":{"objectGroup":"console"}})"));
  }
  ASSERT_TRUE(channel.responsesFor(1).empty());

  // Both temp_context and the weak evaluation promise become unreachable and
  // are collected in the same GC.
  CollectGarbageWithoutStack();

  // Before ContextCollectedCallbacks runs, InspectedContext still exists with
  // an empty v8::Context handle; Scope::initialize must return an error rather
  // than crashing on Enter().
  {
    v8::HandleScope inner_scope(isolate);
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":3,"method":"Runtime.evaluate","params":{"expression":"1","contextId":1}})"));
  }
  ASSERT_EQ(1u, channel.responsesFor(3).size());
  EXPECT_NE(channel.responsesFor(3)[0].find("Cannot find context"),
            std::string::npos);

  // Pumping foreground tasks runs both ContextCollectedCallbacks and
  // DiscardCollectedPromiseTask; call 1 must get exactly one error response.
  EmptyMessageQueues();
  ASSERT_EQ(1u, channel.responsesFor(1).size());
  const std::string& resp = channel.responsesFor(1)[0];
  EXPECT_TRUE(resp.find("Promise was collected") != std::string::npos ||
              resp.find("Execution context was destroyed.") !=
                  std::string::npos)
      << resp;
}

TEST_F(InspectorPromiseCollectionTest,
       CollectedPromiseSettledWithNestedTaskPumpInCallback) {
  v8::Isolate* isolate = v8_isolate();
  isolate->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);

  struct PumpContext {
    InspectorPromiseCollectionTest* test;
    bool called = false;
    bool pumped_task = false;
  } pump_ctx{this, false, false};

  {
    v8::HandleScope inner_scope(isolate);
    v8::Local<v8::Function> pump_fn =
        v8::Function::New(
            v8_context(),
            [](const v8::FunctionCallbackInfo<v8::Value>& info) {
              auto* ctx = GetData<PumpContext>(info);
              ctx->called = true;
              while (v8::platform::PumpMessageLoop(ctx->test->platform(),
                                                   info.GetIsolate())) {
                ctx->pumped_task = true;
              }
            },
            MakeData(isolate, &pump_ctx))
            .ToLocalChecked();
    v8_context()
        ->Global()
        ->Set(v8_context(), NewString("pumpTasks"), pump_fn)
        .Check();
  }

  v8_inspector::V8InspectorClient client;
  CallbackChannel channel;
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  inspector->contextCreated(V8ContextInfo(v8_context(), 1, StringView()));
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), V8Inspector::kFullyTrusted);

  {
    v8::HandleScope inner_scope(isolate);
    session->dispatchProtocolMessage(Utf8View(
        R"json({"id":1,"method":"Runtime.evaluate","params":{"expression":"new Promise(r => { globalThis.resolvePromise = r; })","awaitPromise":true,"returnByValue":true,"objectGroup":"console","contextId":1}})json"));
    ASSERT_TRUE(channel.responsesFor(1).empty());
    RunJS(
        "globalThis.resolvePromise({"
        "  get x() { globalThis.pumpTasks(); return 42; }"
        "});"
        "globalThis.resolvePromise = null;");
  }

  EmptyMessageQueues();

  {
    v8::HandleScope inner_scope(isolate);
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":2,"method":"Runtime.releaseObjectGroup","params":{"objectGroup":"console"}})"));
  }

  // With kExplicit microtasks, the fulfillment reaction job is queued while the
  // weak JSPromise itself is unreachable. GC collects the promise and queues
  // DiscardCollectedPromiseTask.
  CollectGarbageWithoutStack();
  EXPECT_TRUE(channel.responsesFor(1).empty());

  // Running microtasks invokes thenCallback, whose returnByValue serialization
  // runs the getter and pumps foreground tasks while thenCallback is still on
  // the stack.
  isolate->PerformMicrotaskCheckpoint();
  EXPECT_TRUE(pump_ctx.called);
  EXPECT_TRUE(pump_ctx.pumped_task);
  ASSERT_EQ(1u, channel.responsesFor(1).size());
  EXPECT_NE(channel.responsesFor(1)[0].find("\"x\":42"), std::string::npos)
      << channel.responsesFor(1)[0];
  EXPECT_EQ(channel.responsesFor(1)[0].find("Promise was collected"),
            std::string::npos)
      << channel.responsesFor(1)[0];
}
namespace {
class DisallowJsTestClient : public v8_inspector::V8InspectorClient {
 public:
  explicit DisallowJsTestClient(v8::Local<v8::Context> context)
      : context_(context) {}

  v8::Local<v8::Context> ensureDefaultContextInGroup(
      int context_group_id) override {
    ++ensure_default_context_calls_;
    return context_;
  }

  int ensure_default_context_calls() const {
    return ensure_default_context_calls_;
  }

 private:
  v8::Local<v8::Context> context_;
  int ensure_default_context_calls_ = 0;
};
}  // namespace

TEST_F(InspectorTest, DispatchProtocolMessageRespectsDisallowJavascript) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8_context();

  DisallowJsTestClient client(context);
  std::unique_ptr<V8Inspector> inspector =
      V8Inspector::create(isolate, &client);
  inspector->contextCreated(V8ContextInfo(context, 1, StringView()));

  CollectingChannel channel;
  std::unique_ptr<V8InspectorSession> session = inspector->connect(
      1, &channel, toStringView("{}"), V8Inspector::kFullyTrusted);

  RunJS(
      "globalThis.sideEffects = 0;"
      "globalThis.fn = function(x) { globalThis.sideEffects++; return x; };"
      "\n//# sourceURL=https://example.com/app.js");

  auto extract_object_id = [](const std::string& response) {
    const char kKey[] = "\"objectId\":\"";
    size_t start = response.find(kKey);
    CHECK_NE(start, std::string::npos);
    start += strlen(kKey);
    size_t end = response.find('"', start);
    CHECK_NE(end, std::string::npos);
    return response.substr(start, end - start);
  };

  session->dispatchProtocolMessage(Utf8View(
      R"({"id":1,"method":"Runtime.evaluate","params":{"expression":"fn","contextId":1}})"));
  std::string fn_id = extract_object_id(channel.lastResponse().utf8());

  {
    v8::Isolate::DisallowJavascriptExecutionScope no_js(
        isolate,
        v8::Isolate::DisallowJavascriptExecutionScope::THROW_ON_FAILURE);

    // Runtime.evaluate must not bypass DisallowJavascriptExecutionScope.
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":2,"method":"Runtime.evaluate","params":{"expression":"globalThis.sideEffects++","contextId":1}})"));
    EXPECT_NE(channel.lastResponse().utf8().find("exceptionDetails"),
              std::string::npos);

    // Runtime.callFunctionOn with unserializableValue exercises
    // V8InspectorImpl::compileAndRunInternalScript and must also fail without
    // executing JS or leaving an uncaught pending exception.
    std::string call_cmd =
        R"({"id":3,"method":"Runtime.callFunctionOn","params":{"objectId":")" +
        fn_id +
        R"(","functionDeclaration":"function(x) { globalThis.sideEffects++; return x; }","arguments":[{"unserializableValue":"-0"}]}})";
    session->dispatchProtocolMessage(Utf8View(call_cmd));
    EXPECT_NE(channel.lastResponse().utf8().find("\"error\""),
              std::string::npos);
    EXPECT_FALSE(i_isolate()->has_exception());
  }

  {
    v8::Isolate::DisallowJavascriptExecutionScope no_js(
        isolate,
        v8::Isolate::DisallowJavascriptExecutionScope::CRASH_ON_FAILURE);

    // Interrupt-safe commands (Debugger.enable, Debugger.setBreakpointByUrl,
    // Runtime.terminateExecution) must succeed without executing JS, even under
    // CRASH_ON_FAILURE (matching InvokeApiInterruptCallbacks).
    session->dispatchProtocolMessage(
        Utf8View(R"({"id":4,"method":"Debugger.enable"})"));
    EXPECT_EQ(channel.lastResponse().utf8().find("\"error\""),
              std::string::npos);

    session->dispatchProtocolMessage(Utf8View(
        R"({"id":5,"method":"Debugger.setBreakpointByUrl","params":{"lineNumber":0,"urlRegex":"(app)\\.js$"}})"));
    EXPECT_EQ(channel.lastResponse().utf8().find("\"error\""),
              std::string::npos);
    EXPECT_NE(channel.lastResponse().utf8().find("\"locations\":[{"),
              std::string::npos);

    // Runtime.terminateExecution outside any entered context must fall back to
    // an already-registered context via forEachContext without calling
    // ensureDefaultContextInGroup.
    context->Exit();
    session->dispatchProtocolMessage(
        Utf8View(R"({"id":6,"method":"Runtime.terminateExecution"})"));
    context->Enter();
    EXPECT_EQ(0, client.ensure_default_context_calls());
    EXPECT_TRUE(i_isolate()->stack_guard()->CheckTerminateExecution());
  }
  v8::MicrotasksScope::PerformCheckpoint(isolate);
  EXPECT_FALSE(i_isolate()->stack_guard()->CheckTerminateExecution());
  EXPECT_FALSE(isolate->IsExecutionTerminating());
  EXPECT_NE(channel.lastResponse().utf8().find("\"id\":6"), std::string::npos);
  EXPECT_EQ(channel.lastResponse().utf8().find("\"error\""), std::string::npos);

  struct TerminateInterruptData {
    Isolate* i_isolate;
    V8InspectorSession* session;
    const char* message;
  };
  auto terminate_on_interrupt = [](v8::Isolate* isolate, void* raw_data) {
    auto* data = static_cast<TerminateInterruptData*>(raw_data);
    EXPECT_TRUE(isolate->InContext());
    data->session->dispatchProtocolMessage(Utf8View(data->message));
    EXPECT_TRUE(data->i_isolate->stack_guard()->CheckTerminateExecution());
  };

  // Runtime.terminateExecution inside an interrupt with `context` (same group)
  // entered uses `currentContext` and unwinds JS execution cleanly.
  v8::Local<v8::Script> loop_script =
      v8::Script::Compile(context, NewString("while (true) {}"))
          .ToLocalChecked();
  TerminateInterruptData same_group_interrupt{
      i_isolate(), session.get(),
      R"({"id":7,"method":"Runtime.terminateExecution"})"};
  isolate->RequestInterrupt(terminate_on_interrupt, &same_group_interrupt);
  EXPECT_TRUE(loop_script->Run(context).IsEmpty());
  EXPECT_EQ(0, client.ensure_default_context_calls());
  EXPECT_FALSE(i_isolate()->stack_guard()->CheckTerminateExecution());
  EXPECT_FALSE(isolate->IsExecutionTerminating());
  EXPECT_NE(channel.lastResponse().utf8().find("\"id\":7"), std::string::npos);
  EXPECT_EQ(channel.lastResponse().utf8().find("\"error\""), std::string::npos);

  // Runtime.terminateExecution inside an interrupt while another context group
  // is entered on the same Isolate falls back to `currentContext` and unwinds.
  v8::Local<v8::Context> other_context = v8::Context::New(isolate);
  inspector->contextCreated(V8ContextInfo(other_context, 2, StringView()));
  {
    v8::Context::Scope other_scope(other_context);
    v8::Local<v8::Script> other_loop_script =
        v8::Script::Compile(other_context, NewString("while (true) {}"))
            .ToLocalChecked();
    TerminateInterruptData cross_group_interrupt{
        i_isolate(), session.get(),
        R"({"id":8,"method":"Runtime.terminateExecution"})"};
    isolate->RequestInterrupt(terminate_on_interrupt, &cross_group_interrupt);
    EXPECT_TRUE(other_loop_script->Run(other_context).IsEmpty());
  }
  EXPECT_EQ(0, client.ensure_default_context_calls());
  EXPECT_FALSE(i_isolate()->stack_guard()->CheckTerminateExecution());
  EXPECT_FALSE(isolate->IsExecutionTerminating());
  EXPECT_NE(channel.lastResponse().utf8().find("\"id\":8"), std::string::npos);
  EXPECT_EQ(channel.lastResponse().utf8().find("\"error\""), std::string::npos);

  v8::Local<v8::Value> side_effects = RunJS("String(globalThis.sideEffects)");
  v8::String::Utf8Value side_effects_utf8(isolate, side_effects);
  EXPECT_EQ("0", std::string(*side_effects_utf8));
}

TEST_F(InspectorTest, ConsoleCallbacksAfterInspectorDestruction) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8_context();

  v8_inspector::V8InspectorClient default_client;
  std::unique_ptr<V8Inspector> inspector;
  NoopChannel channel;
  std::unique_ptr<V8InspectorSession> session;

  auto reset_inspector = [&]() {
    session.reset();
    inspector.reset();
  };
  auto init_inspector = [&]() {
    reset_inspector();
    inspector = V8Inspector::create(isolate, &default_client);
    V8ContextInfo context_info(context, 1, StringView());
    context_info.hasMemoryOnConsole = true;
    inspector->contextCreated(context_info);
    session = inspector->connect(1, &channel, StringView(),
                                 V8Inspector::kFullyTrusted);
    session->dispatchProtocolMessage(Utf8View(
        R"({"id":1,"method":"Runtime.evaluate","params":{"expression":"globalThis.stashedKeys = keys; globalThis.stashedDir = dir; globalThis.stashedInspect = inspect; globalThis.stashedQueryObjects = queryObjects; globalThis.preExistingTask = console.createTask('pre');","contextId":1,"includeCommandLineAPI":true}})"));
  };

  using ResetFn = std::function<void()>;
  ResetFn reset_cb = reset_inspector;
  auto destroy_callback = [](const v8::FunctionCallbackInfo<v8::Value>& info) {
    auto* cb = static_cast<ResetFn*>(info.Data().As<v8::External>()->Value(
        v8::kExternalPointerTypeTagDefault));
    (*cb)();
    info.GetReturnValue().Set(7);
  };
  v8::Local<v8::Function> destroy_fn =
      v8::Function::New(context, destroy_callback,
                        v8::External::New(isolate, &reset_cb,
                                          v8::kExternalPointerTypeTagDefault))
          .ToLocalChecked();
  CHECK(context->Global()
            ->Set(context, NewString("teardownInspector"), destroy_fn)
            .FromJust());

  // 1. Direct calls to console extensions and stashed CommandLineAPI functions
  // after V8Inspector has been torn down must behave as no-ops rather than
  // crashing.
  init_inspector();
  reset_inspector();
  EXPECT_TRUE(RunJS("console.createTask('post-teardown')")->IsUndefined());
  EXPECT_TRUE(RunJS("console.memory")->IsUndefined());
  RunJS("console.memory = {}");
  EXPECT_TRUE(RunJS("preExistingTask.run(() => 1)")->IsUndefined());
  EXPECT_TRUE(RunJS("stashedKeys({a: 1})")->IsUndefined());
  EXPECT_TRUE(RunJS("stashedDir({})")->IsUndefined());

  // 2. Tearing down V8Inspector reentrantly inside a console task callback.
  init_inspector();
  v8::Local<v8::Value> task_res =
      RunJS("console.createTask('nested').run(teardownInspector)");
  EXPECT_EQ(7, task_res->Int32Value(context).FromJust());
  EXPECT_EQ(nullptr, inspector.get());

  // 3. Tearing down V8Inspector reentrantly during console label conversion
  // and CommandLineAPI option/argument inspection.
  init_inspector();
  RunJS("console.count({ toString() { teardownInspector(); return 'x'; } })");
  EXPECT_EQ(nullptr, inspector.get());

  init_inspector();
  RunJS(
      "console.timeStamp({ toString() { teardownInspector(); return 't'; } })");
  EXPECT_EQ(nullptr, inspector.get());

  init_inspector();
  RunJS(
      "stashedInspect({}, { get focus() { teardownInspector(); return false; } "
      "})");
  EXPECT_EQ(nullptr, inspector.get());

  init_inspector();
  RunJS(
      "stashedQueryObjects(new Proxy(function() {}, { get() { "
      "teardownInspector(); return {}; } }))");
  EXPECT_EQ(nullptr, inspector.get());
}

TEST_F(InspectorTest, NoUAFOnInspectorTeardownWithAsyncCallStackDepth) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8_context();

  class TrackingClient : public v8_inspector::V8InspectorClient {
   public:
    void maxAsyncCallStackDepthChanged(int depth) override {
      last_depth_ = depth;
      if (on_depth_changed_) on_depth_changed_(depth);
    }
    void endEnsureAllContextsInGroup(int) override {
      ++end_ensure_contexts_count_;
    }
    int last_depth() const { return last_depth_; }
    int end_ensure_contexts_count() const { return end_ensure_contexts_count_; }
    void set_on_depth_changed(std::function<void(int)> cb) {
      on_depth_changed_ = std::move(cb);
    }

   private:
    int last_depth_ = 0;
    int end_ensure_contexts_count_ = 0;
    std::function<void(int)> on_depth_changed_;
  };

  TrackingClient client;
  NoopChannel channel;
  auto inspector = V8Inspector::create(isolate, &client);
  inspector->contextCreated(V8ContextInfo(context, 1, StringView()));
  auto session =
      inspector->connect(1, &channel, StringView(), V8Inspector::kFullyTrusted);

  // Enable Runtime (without Debugger) and set async call stack depth.
  session->dispatchProtocolMessage(
      toStringView(R"({"id":1,"method":"Runtime.enable"})"));
  session->dispatchProtocolMessage(toStringView(
      R"({"id":2,"method":"Debugger.setAsyncCallStackDepth","params":{"maxDepth":8}})"));
  EXPECT_EQ(8, client.last_depth());

  // Re-entering Runtime.disable() during maxAsyncCallStackDepthChanged(0) must
  // be a no-op (no double endEnsureAllContextsInGroup).
  bool reentered = false;
  client.set_on_depth_changed([&](int depth) {
    if (depth == 0 && !reentered) {
      reentered = true;
      session->dispatchProtocolMessage(
          toStringView(R"({"id":99,"method":"Runtime.disable"})"));
    }
  });
  session->dispatchProtocolMessage(
      toStringView(R"({"id":3,"method":"Runtime.disable"})"));
  client.set_on_depth_changed(nullptr);
  EXPECT_TRUE(reentered);
  EXPECT_EQ(0, client.last_depth());
  EXPECT_EQ(1, client.end_ensure_contexts_count());

  // Multi-session max depth tracking via Runtime.setAsyncCallStackDepth:
  // disabling one session lowers max depth to the remaining session's depth.
  auto session2 =
      inspector->connect(1, &channel, StringView(), V8Inspector::kFullyTrusted);
  session->dispatchProtocolMessage(
      toStringView(R"({"id":4,"method":"Runtime.enable"})"));
  session2->dispatchProtocolMessage(
      toStringView(R"({"id":5,"method":"Runtime.enable"})"));
  session->dispatchProtocolMessage(toStringView(
      R"({"id":6,"method":"Runtime.setAsyncCallStackDepth","params":{"maxDepth":8}})"));
  session2->dispatchProtocolMessage(toStringView(
      R"({"id":7,"method":"Runtime.setAsyncCallStackDepth","params":{"maxDepth":4}})"));
  EXPECT_EQ(8, client.last_depth());
  session->dispatchProtocolMessage(
      toStringView(R"({"id":8,"method":"Runtime.disable"})"));
  EXPECT_EQ(4, client.last_depth());

  // Destroying the session re-entrantly inside maxAsyncCallStackDepthChanged(0)
  // must not use-after-free V8RuntimeAgentImpl.
  client.set_on_depth_changed([&](int depth) {
    if (depth == 0) session2.reset();
  });
  session2->dispatchProtocolMessage(
      toStringView(R"({"id":9,"method":"Runtime.disable"})"));
  client.set_on_depth_changed(nullptr);
  EXPECT_EQ(nullptr, session2.get());
  EXPECT_EQ(0, client.last_depth());

  // Re-enable Runtime on session and verify destructor-driven teardown
  // clears async call stack depth when Runtime is still enabled.
  session->dispatchProtocolMessage(
      toStringView(R"({"id":10,"method":"Runtime.enable"})"));
  session->dispatchProtocolMessage(toStringView(
      R"({"id":11,"method":"Runtime.setAsyncCallStackDepth","params":{"maxDepth":8}})"));
  EXPECT_EQ(8, client.last_depth());
  session.reset();
  EXPECT_EQ(0, client.last_depth());
  inspector.reset();

  // Promises and async functions must not dereference freed V8Debugger.
  RunJS("Promise.resolve(1).then(v => v + 1); (async () => await 1)();");
  isolate->PerformMicrotaskCheckpoint();
}

namespace {

unsigned CountAllTrackedAllocations(const AllocationTraceNode* node) {
  unsigned total = node->allocation_count();
  for (const AllocationTraceNode* child : node->children()) {
    total += CountAllTrackedAllocations(child);
  }
  return total;
}

}  // namespace

TEST_F(InspectorTest, HeapProfilerRestartTrackingHeapObjects) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8_context();
  Heap* heap = i_isolate()->heap();
  HeapProfiler* heap_profiler = heap->heap_profiler();

  v8_inspector::V8InspectorClient client;
  NoopChannel channel;
  auto inspector = V8Inspector::create(isolate, &client);
  inspector->contextCreated(V8ContextInfo(context, 1, StringView()));
  auto session =
      inspector->connect(1, &channel, StringView(), V8Inspector::kFullyTrusted);

  // Use deterministic C++ API allocations to avoid JS tier-up/flushing noise
  // under stress variants.
  auto allocate_ten = [&]() {
    v8::HandleScope inner(isolate);
    for (int i = 0; i < 10; ++i) {
      v8::Object::New(isolate);
    }
  };
  allocate_ten();

  EXPECT_EQ(nullptr, heap_profiler->allocation_tracker());
  EXPECT_FALSE(heap->has_heap_object_allocation_tracker());

  session->dispatchProtocolMessage(
      toStringView(R"({"id":1,"method":"HeapProfiler.enable"})"));
  session->dispatchProtocolMessage(toStringView(
      R"({"id":2,"method":"HeapProfiler.startTrackingHeapObjects","params":{"trackAllocations":true}})"));
  AllocationTracker* first_tracker = heap_profiler->allocation_tracker();
  ASSERT_NE(nullptr, first_tracker);
  EXPECT_TRUE(heap->has_heap_object_allocation_tracker());

  allocate_ten();
  unsigned first_count =
      CountAllTrackedAllocations(first_tracker->trace_tree()->root());
  EXPECT_EQ(10u, first_count);

  // Restarting allocation tracking while already active must install a fresh
  // AllocationTracker without hitting DCHECK or double-registering the tracker
  // (which would double recorded allocation counts to 20 in Release builds).
  session->dispatchProtocolMessage(toStringView(
      R"({"id":3,"method":"HeapProfiler.startTrackingHeapObjects","params":{"trackAllocations":true}})"));
  AllocationTracker* second_tracker = heap_profiler->allocation_tracker();
  ASSERT_NE(nullptr, second_tracker);
  EXPECT_TRUE(heap->has_heap_object_allocation_tracker());
  EXPECT_EQ(0u,
            CountAllTrackedAllocations(second_tracker->trace_tree()->root()));

  allocate_ten();
  unsigned second_count =
      CountAllTrackedAllocations(second_tracker->trace_tree()->root());
  EXPECT_EQ(first_count, second_count);

  // Restarting with trackAllocations: false must tear down allocation_tracker_
  // and unregister HeapProfiler from Heap::allocation_trackers_.
  session->dispatchProtocolMessage(toStringView(
      R"({"id":4,"method":"HeapProfiler.startTrackingHeapObjects","params":{"trackAllocations":false}})"));
  EXPECT_EQ(nullptr, heap_profiler->allocation_tracker());
  EXPECT_FALSE(heap->has_heap_object_allocation_tracker());

  allocate_ten();
  session->dispatchProtocolMessage(toStringView(
      R"({"id":5,"method":"HeapProfiler.stopTrackingHeapObjects","params":{"reportProgress":false}})"));
  EXPECT_EQ(nullptr, heap_profiler->allocation_tracker());
  EXPECT_FALSE(heap->has_heap_object_allocation_tracker());
}
}  // namespace internal
}  // namespace v8
