#pragma once

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#if HAVE_OPENSSL && HAVE_DTLS

#include <aliased_struct.h>
#include <env.h>
#include <handle_wrap.h>
#include <node_sockaddr.h>
#include <uv.h>
#include <v8.h>

#include <openssl/ssl.h>

#include <memory>
#include <unordered_map>
#include <vector>

#include "dtls.h"
#include "dtls_context.h"
#include "dtls_session.h"

namespace node::dtls {

// Shared C++ <-> JS state for a DTLS endpoint.
struct DTLSEndpointStateData {
  uint8_t bound = 0;
  uint8_t listening = 0;
  uint8_t closing = 0;
  uint8_t destroyed = 0;
  uint32_t session_count = 0;
  uint8_t busy = 0;
};

// Stats collected for a DTLS endpoint, backed by a BigUint64Array.
struct DTLSEndpointStats {
  DTLS_ENDPOINT_STATS(DTLS_STAT_FIELD)
};

// DTLSEndpoint manages a single UDP socket and dispatches incoming
// datagrams to the appropriate DTLSSession based on the remote address.
// For server mode, it validates each new peer's address with a cookie
// exchange before creating a session for it: statelessly via
// DTLSv1_listen() when only DTLS 1.2 is enabled, and through a pending
// handshake when DTLS 1.3 is (see AcceptPendingHandshake()).
class DTLSEndpoint final : public HandleWrap {
 public:
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static void InitPerContext(v8::Local<v8::Object> target,
                             v8::Local<v8::Context> context,
                             Environment* env);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);

  DTLSEndpoint(Environment* env, v8::Local<v8::Object> wrap);

  // Bind the UDP socket to the given address.
  int Bind(const SocketAddress& address);

  // Start listening for incoming DTLS connections (server mode).
  // |context| provides the SSL_CTX for creating new sessions.
  int Listen(DTLSContext* context);

  // Initiate a client connection to the given address.
  // |servername|/|verify_host|/|verify_is_ip| configure SNI and peer identity
  // verification on the client SSL before the handshake begins; see
  // DTLSSession::Create.
  // Returns the created DTLSSession.
  BaseObjectPtr<DTLSSession> Connect(
      DTLSContext* context,
      const SocketAddress& remote,
      const char* servername = nullptr,
      const char* verify_host = nullptr,
      bool verify_is_ip = false,
      const ncrypto::Buffer<const unsigned char>& resume = {});

  // Send a raw UDP datagram to the given address.
  // Called by DTLSSession to send encrypted packets.
  int SendTo(const SocketAddress& dest, const uint8_t* data, size_t len);

  // Remove a session from the endpoint (called on session close/destroy).
  void RemoveSession(const SocketAddress& addr);

  // Enter a session promoted from a pending handshake into the session table
  // and emit it to JavaScript. Called by the session once OpenSSL has
  // verified the cookie its peer returned.
  void AnnounceSession(DTLSSession* session);

  // Close the endpoint gracefully (close all sessions first).
  void CloseGracefully();

  // Immediately destroy the endpoint.
  void Destroy();

  // Get the JS callback function for a given callback index.
  v8::Local<v8::Function> GetCallback(int index) const;

  // Set the JS callbacks.
  void SetCallbacks(v8::Local<v8::Object> callbacks);

  bool is_listening() const { return listening_; }
  uint32_t mtu() const { return mtu_; }
  uint64_t handshake_timeout() const { return handshake_timeout_; }
  uint32_t ccm8_integrity_limit() const { return ccm8_integrity_limit_; }
  uint32_t initial_retransmit_timeout() const {
    return initial_retransmit_timeout_;
  }
  uint64_t idle_timeout() const { return idle_timeout_; }

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(DTLSEndpoint)
  SET_SELF_SIZE(DTLSEndpoint)

 private:
  // JS binding methods
  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoBind(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoListen(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoConnect(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoClose(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoDestroy(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetState(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetStats(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetAddress(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetMTU(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSocketOptions(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetHandshakeTimeout(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCcm8IntegrityLimit(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetInitialRetransmitTimeout(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetIdleTimeout(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSessionLimits(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoSetCallbacks(const v8::FunctionCallbackInfo<v8::Value>& args);

  // libuv callbacks
  static void OnAlloc(uv_handle_t* handle,
                      size_t suggested_size,
                      uv_buf_t* buf);
  static void OnRecv(uv_udp_t* handle,
                     ssize_t nread,
                     const uv_buf_t* buf,
                     const struct sockaddr* addr,
                     unsigned int flags);
  static void OnSend(uv_udp_send_t* req, int status);

  // Called by HandleWrap after uv_close completes.
  void OnClose() override;

  // Process an incoming datagram.
  void ProcessDatagram(const uint8_t* data,
                       size_t len,
                       const SocketAddress& remote);

  // True if another server session can be accepted from this address without
  // exceeding either cap.
  bool HasCapacityFor(const SocketAddress& remote) const;

  // True if the datagram could plausibly be a ClientHello. Used to reject
  // obvious junk before allocating an SSL for it.
  static bool CouldBeClientHello(const uint8_t* data, size_t len);

  // Handle a new client connection (server mode).
  void AcceptConnection(const uint8_t* data,
                        size_t len,
                        const SocketAddress& remote);

  // A server handshake that has not completed the cookie exchange. Bare: no
  // DTLSSession and no JavaScript object, so a forged source address costs
  // an SSL and nothing the garbage collector has to see.
  //
  // DTLSv1_listen() cannot be used once DTLS 1.3 is enabled. It only speaks
  // HelloVerifyRequest, and quietly caps the handshake at DTLS 1.2 to make
  // that work. Nor can the exchange be stateless the way DTLSv1_listen()
  // makes it: a DTLS 1.3 ClientHello carrying a post-quantum key share does
  // not fit in one datagram at the default MTU, and OpenSSL does not accept
  // the second ClientHello (message_seq 1) on a fresh SSL. So the SSL is
  // kept, with SSL_OP_COOKIE_EXCHANGE, and OpenSSL sends whichever of
  // HelloVerifyRequest or HelloRetryRequest the negotiated version calls
  // for, and retransmits it if the first ClientHello is retransmitted.
  struct PendingHandshake {
    ncrypto::SSLPointer ssl;
    BIO* enc_in = nullptr;   // Owned by ssl.
    BIO* enc_out = nullptr;  // Owned by ssl.
    PendingHandshakeState state;
    uint64_t expires_at = 0;  // Milliseconds, uv_hrtime() based.
    // The datagrams of the first ClientHello, kept until the cookie flight
    // is sent when the server has a psk callback, so that the ClientHello
    // can be processed again; see RetryWithPSK(). first_flight_bytes is
    // their total size, and stops at kMaxFirstFlightBytes, past which none
    // are kept.
    std::vector<std::vector<uint8_t>> first_flight;
    size_t first_flight_bytes = 0;
  };

  // Make |pending|'s SSL, replacing any it has. False on failure.
  bool InitPendingSSL(PendingHandshake* pending);

  // A first ClientHello failed while the server's psk callback was left
  // unasked, for want of a certificate OpenSSL could use with it. Process it
  // again from its kept datagrams, asking the callback this time, as for a
  // server with no certificate. True if it was.
  bool RetryWithPSK(PendingHandshake* pending, const SocketAddress& remote);

  // Start a pending handshake for |remote| with its first datagram.
  void AcceptPendingHandshake(const uint8_t* data,
                              size_t len,
                              const SocketAddress& remote);

  // Feed a datagram to |remote|'s pending handshake. Once it is suspended at
  // the ClientHello carrying the cookie back, wrap it in an unannounced
  // DTLSSession and hand that the rest of the handshake.
  void DrivePendingHandshake(const uint8_t* data,
                             size_t len,
                             const SocketAddress& remote);

  // Drop expired pending handshakes and, if the table is still full, the
  // oldest one. True if there is room for another.
  bool MakeRoomForPendingHandshake();

  uv_udp_t handle_;

  // Reusable receive buffer for uv_udp_recv (see OnAlloc). libuv delivers one
  // datagram at a time and OnRecv consumes each before the next OnAlloc, so a
  // single buffer per endpoint avoids a heap allocation on every packet.
  std::vector<char> recv_buf_;

  // Session table: remote address -> session. PeerMap and not Map: two
  // datagrams from one peer must find one session, and operator== would treat
  // them as different peers over a sin6_flowinfo the sender is free to vary.
  SocketAddress::PeerMap<BaseObjectPtr<DTLSSession>> sessions_;

  // Concurrent sessions per source IP, ignoring port, so one host cannot fill
  // the whole table. Entries are erased when their count reaches zero, so this
  // stays proportional to the number of distinct peers, not to peers ever
  // seen.
  SocketAddress::IpMap<uint32_t> sessions_per_host_;

  // Server handshakes still completing the cookie exchange.
  SocketAddress::PeerMap<std::unique_ptr<PendingHandshake>> pending_;

  // Sessions promoted from a pending handshake whose cookie has not been
  // verified yet. Not in sessions_, not counted, and not known to
  // JavaScript; moved over by AnnounceSession().
  SocketAddress::PeerMap<BaseObjectPtr<DTLSSession>> validating_;

  // Server context (set when listening).
  BaseObjectPtr<DTLSContext> server_context_;

  // JS callbacks
  v8::Global<v8::Function> callbacks_[DTLS_CB_COUNT];

  AliasedStruct<DTLSEndpointStateData> state_;
  AliasedStruct<DTLSEndpointStats> stats_;

  // Strong self-reference held while a graceful close/destroy is in flight, so
  // the wrapper is not garbage-collected before OnClose() runs and reports the
  // close. Cleared in OnClose().
  BaseObjectPtr<DTLSEndpoint> self_ref_;

  bool listening_ = false;
  // Maximum size of a DTLS datagram, i.e. the UDP payload, not the
  // application payload -- a record carries less than this once its header
  // and MAC are counted. Read by DTLSSession when it creates its SSL, so a
  // change only affects sessions created afterwards.
  uint32_t mtu_ = 1200;

  // Applied by Bind(). Dual stack unless asked otherwise, as in node:quic and
  // node:dgram; this used to be forced on for every IPv6 address, so an
  // endpoint on :: could not be reached over IPv4 at all.
  bool ipv6_only_ = false;

  // SO_REUSEPORT: several processes bind the same port and the kernel spreads
  // datagrams between them. Not SO_REUSEADDR, which on Linux lets the last
  // binder take the port from a running server.
  bool reuse_port_ = false;

  // Applied after the bind succeeds. Zero leaves the operating system's
  // default alone, which is what not naming the option means.
  uint32_t udp_receive_buffer_size_ = 0;
  uint32_t udp_send_buffer_size_ = 0;
  uint32_t udp_ttl_ = 0;

  // Milliseconds a handshake may take before it is abandoned; 0 disables it.
  uint64_t handshake_timeout_ = 60000;

  // The AEAD integrity limit for sessions that negotiate AES-CCM-8; see
  // DTLSSession::SetUsageLimits(). JavaScript keeps it within bounds.
  uint32_t ccm8_integrity_limit_ = 128;

  // Milliseconds before the first retransmission of a flight, until the
  // session has measured a round trip, or 0 for the default of 1 second. Read
  // by DTLSSession when it is created. Pending handshakes never retransmit, so
  // it does not apply there.
  uint32_t initial_retransmit_timeout_ = 0;
  // Milliseconds an open session may go without hearing from its peer, or 0
  // for no limit. See DTLSSession::IdleDeadline().
  uint64_t idle_timeout_ = 0;

  // Caps on accepted server sessions. Zero means unlimited.
  uint32_t max_sessions_ = 0;
  uint32_t max_sessions_per_host_ = 0;
};

}  // namespace node::dtls

#endif  // HAVE_OPENSSL && HAVE_DTLS
#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
