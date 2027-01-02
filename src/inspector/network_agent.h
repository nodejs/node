#ifndef SRC_INSPECTOR_NETWORK_AGENT_H_
#define SRC_INSPECTOR_NETWORK_AGENT_H_

#include "base_object.h"
#include "env.h"
#include "io_agent.h"
#include "network_requests_buffer.h"
#include "network_resource_manager.h"
#include "node/inspector/protocol/Network.h"
#include "v8-inspector.h"

#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace node {
namespace inspector {

class NetworkInspector;

// An opaque, GC-managed snapshot shared by all sessions observing a request.
class NetworkInitiator final : public BaseObject {
 public:
  NetworkInitiator(Environment* env,
                   v8::Local<v8::Object> object,
                   std::unique_ptr<v8_inspector::V8StackTrace> stack);

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static NetworkInitiator* FromObject(Environment* env,
                                      v8::Local<v8::Object> object);

  const v8_inspector::V8StackTrace* stack() const { return stack_.get(); }

  SET_NO_MEMORY_INFO()
  SET_MEMORY_INFO_NAME(NetworkInitiator)
  SET_SELF_SIZE(NetworkInitiator)

 private:
  std::unique_ptr<v8_inspector::V8StackTrace> stack_;
};

class NetworkAgent : public protocol::Network::Backend {
 public:
  explicit NetworkAgent(
      NetworkInspector* inspector,
      v8_inspector::V8Inspector* v8_inspector,
      Environment* env,
      std::shared_ptr<NetworkResourceManager> network_resource_manager);

  void Wire(protocol::UberDispatcher* dispatcher);

  protocol::DispatchResponse enable(
      std::optional<int> in_maxTotalBufferSize,
      std::optional<int> in_maxResourceBufferSize) override;

  protocol::DispatchResponse disable() override;

  protocol::DispatchResponse getRequestPostData(
      const protocol::String& in_requestId,
      protocol::String* out_postData,
      bool* out_base64Encoded) override;

  protocol::DispatchResponse getResponseBody(
      const protocol::String& in_requestId,
      protocol::String* out_body,
      bool* out_base64Encoded) override;

  protocol::DispatchResponse streamResourceContent(
      const protocol::String& in_requestId,
      protocol::Binary* out_bufferedData) override;

  protocol::DispatchResponse loadNetworkResource(
      const protocol::String& in_url,
      std::unique_ptr<protocol::Network::LoadNetworkResourcePageResult>*
          out_resource) override;

  void emitNotification(v8::Local<v8::Context> context,
                        const protocol::String& event,
                        v8::Local<v8::Object> params);

  void requestWillBeSent(v8::Local<v8::Context> context,
                         v8::Local<v8::Object> params);

  void responseReceived(v8::Local<v8::Context> context,
                        v8::Local<v8::Object> params);

  void loadingFailed(v8::Local<v8::Context> context,
                     v8::Local<v8::Object> params);

  void loadingFinished(v8::Local<v8::Context> context,
                       v8::Local<v8::Object> params);

  void dataSent(v8::Local<v8::Context> context, v8::Local<v8::Object> params);

  void dataReceived(v8::Local<v8::Context> context,
                    v8::Local<v8::Object> params);

  void webSocketCreated(v8::Local<v8::Context> context,
                        v8::Local<v8::Object> params);
  void webSocketWillSendHandshakeRequest(v8::Local<v8::Context> context,
                                         v8::Local<v8::Object> params);
  void webSocketClosed(v8::Local<v8::Context> context,
                       v8::Local<v8::Object> params);
  void webSocketHandshakeResponseReceived(v8::Local<v8::Context> context,
                                          v8::Local<v8::Object> params);
  void webSocketFrameReceived(v8::Local<v8::Context> context,
                              v8::Local<v8::Object> params);
  void webSocketFrameSent(v8::Local<v8::Context> context,
                          v8::Local<v8::Object> params);

 private:
  std::unique_ptr<protocol::Network::Initiator> createInitiator(
      v8::Local<v8::Context> context, v8::Local<v8::Object> params);
  std::unique_ptr<protocol::Network::Headers> createHeadersFromObject(
      v8::Local<v8::Context> context, v8::Local<v8::Object> headers_obj);
  std::unique_ptr<protocol::Network::Request> createRequestFromObject(
      v8::Local<v8::Context> context, v8::Local<v8::Object> request);
  std::unique_ptr<protocol::Network::Response> createResponseFromObject(
      v8::Local<v8::Context> context, v8::Local<v8::Object> response);
  std::unique_ptr<protocol::Network::WebSocketRequest> createWebSocketRequest(
      v8::Local<v8::Context> context, v8::Local<v8::Object> request);
  std::unique_ptr<protocol::Network::WebSocketResponse> createWebSocketResponse(
      v8::Local<v8::Context> context, v8::Local<v8::Object> response);
  std::unique_ptr<protocol::Network::WebSocketFrame> createWebSocketFrame(
      v8::Local<v8::Context> context, v8::Local<v8::Object> response);

  NetworkInspector* inspector_;
  v8_inspector::V8Inspector* v8_inspector_;
  std::shared_ptr<protocol::Network::Frontend> frontend_;

  using EventNotifier = void (NetworkAgent::*)(v8::Local<v8::Context> context,
                                               v8::Local<v8::Object>);
  std::unordered_map<protocol::String, EventNotifier> event_notifier_map_;
  Environment* env_;
  std::shared_ptr<NetworkResourceManager> network_resource_manager_;

  // Per-resource buffer size in bytes to use when preserving network payloads
  // (XHRs, etc).
  size_t max_resource_buffer_size_ = 5 * 1024 * 1024;  // 5MB
  RequestsBuffer requests_;
  std::unordered_set<protocol::String> active_websockets_;
};

}  // namespace inspector
}  // namespace node

#endif  // SRC_INSPECTOR_NETWORK_AGENT_H_
