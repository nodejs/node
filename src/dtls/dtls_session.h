#pragma once

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#if HAVE_OPENSSL && HAVE_DTLS

#include <aliased_struct.h>
#include <async_wrap.h>
#include <base_object.h>
#include <env.h>
#include <ncrypto.h>
#include <node_sockaddr.h>
#include <timer_wrap.h>
#include <uv.h>
#include <v8.h>

#include <openssl/bio.h>
#include <openssl/ssl.h>

#include "dtls.h"

#include <deque>
#include <string>
#include <vector>

namespace node::dtls {

class DTLSContext;
class DTLSEndpoint;

// Shared C++ <-> JS state for a DTLS session.
struct DTLSSessionStateData {
  uint8_t handshaking = 0;
  uint8_t open = 0;
  uint8_t closing = 0;
  uint8_t destroyed = 0;
  uint8_t has_message_listener = 0;
  // Gates SSLKeylogCallback. Secrets are only turned into JS strings when the
  // application has actually asked for them.
  uint8_t has_keylog_listener = 0;
};

// Stats collected for a DTLS session, backed by a BigUint64Array.
struct DTLSSessionStats {
  DTLS_SESSION_STATS(DTLS_STAT_FIELD)
};

// DTLSSession represents a single DTLS association with a remote peer.
// It wraps an OpenSSL SSL* object configured for DTLS, using memory BIOs
// to interface with the endpoint's UDP socket.
class DTLSSession final : public AsyncWrap {
 public:
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static void InitPerContext(v8::Local<v8::Object> target,
                             v8::Local<v8::Context> context,
                             Environment* env);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);

  // Test-only (--expose-internals): replace the AEAD usage limits of every
  // session whose handshake completes afterwards. Takes the confidentiality
  // and integrity limits as numbers; 0 restores the negotiated cipher's own.
  static void SetAeadLimitsForTesting(
      const v8::FunctionCallbackInfo<v8::Value>& args);

  // Create a new DTLS session.
  // |endpoint| - the owning endpoint (for sending packets)
  // |ssl_ctx| - the SSL_CTX to create the SSL* from
  // |remote| - the peer address
  // |is_server| - true if this is a server-side session
  // |servername|   - SNI to advertise (client only); nullptr to omit.
  // |verify_host|  - expected peer identity to verify (client only);
  //                  nullptr disables identity checking.
  // |verify_is_ip| - true if |verify_host| is an IP literal (verified
  //                  against iPAddress SANs) rather than a DNS name.
  // |resume|       - DER-encoded SSL_SESSION to resume (client only), or an
  //                  empty span for a full handshake. Like servername this
  //                  has to be applied before the ClientHello is emitted, so
  //                  it is a creation parameter rather than a setter.
  static BaseObjectPtr<DTLSSession> Create(
      Environment* env,
      DTLSEndpoint* endpoint,
      DTLSContext* context,
      const SocketAddress& remote,
      bool is_server,
      const char* servername = nullptr,
      const char* verify_host = nullptr,
      bool verify_is_ip = false,
      const ncrypto::Buffer<const unsigned char>& resume = {});

  // Create a session from an already-initialized SSL object.
  // Used by the server after DTLSv1_listen() returns 1 — the SSL
  // has already verified the cookie and is ready to continue.
  static BaseObjectPtr<DTLSSession> CreateFromSSL(Environment* env,
                                                  DTLSEndpoint* endpoint,
                                                  DTLSContext* context,
                                                  ncrypto::SSLPointer ssl,
                                                  BIO* enc_in,
                                                  BIO* enc_out,
                                                  const SocketAddress& remote);

  ~DTLSSession() override;

  // Called by the endpoint when a datagram arrives from this session's peer.
  void Receive(const uint8_t* data, size_t len);

  // Send application data to the peer.
  int Send(const uint8_t* data, size_t len);

  // Start a DTLS 1.3 KeyUpdate, asking the peer to update its own sending
  // keys too when |request_peer| is set. Throws and returns false if the
  // session cannot update its keys now.
  bool UpdateKey(bool request_peer);

  // Initiate a graceful shutdown (sends close_notify).
  void Close();

  // Immediately destroy the session without sending close_notify.
  void Destroy();

  const SocketAddress& remote_address() const { return remote_address_; }
  bool is_server() const { return is_server_; }
  bool is_handshake_complete() const { return handshake_complete_; }
  bool is_closed() const { return closed_; }

  // A server session promoted from a pending handshake starts out neither
  // validated nor announced: the endpoint hands it the ClientHello that
  // should carry the cookie back, and only once OpenSSL has verified that
  // cookie is the session announced to JavaScript. Until then nothing is
  // emitted, a failure tears it down silently, and the JavaScript SNI and PSK
  // callbacks are not run for it. Every other session is both from the start.
  void AwaitAddressValidation();
  void OnAddressValidated() { address_validated_ = true; }
  bool address_validated() const { return address_validated_; }
  bool announced() const { return announced_; }

  // A new resumable session is available; reported once Cycle() is done,
  // since OpenSSL calls this from inside SSL_read() or SSL_do_handshake().
  // Several can arrive in one pass, as retransmitted tickets do.
  void OnNewSessionTicket(const SSL_SESSION* session);

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(DTLSSession)
  SET_SELF_SIZE(DTLSSession)

  // Public constructor required by MakeBaseObject<>.
  DTLSSession(Environment* env,
              v8::Local<v8::Object> wrap,
              DTLSEndpoint* endpoint,
              ncrypto::SSLPointer ssl,
              BIO* enc_in,
              BIO* enc_out,
              const SocketAddress& remote,
              bool is_server);

 private:
  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoSend(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoClose(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoDestroy(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetState(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetStats(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetRemoteAddress(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetProtocol(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetCipher(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetPeerCertificate(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetPeerX509Certificate(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetALPNProtocol(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void ExportKeyingMaterial(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetSRTPProfile(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetServername(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetSession(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void WasReused(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetVerifyError(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoStart(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void DoUpdateKey(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetMTU(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetMTU(const v8::FunctionCallbackInfo<v8::Value>& args);

 public:
  // The core state machine pump. Processes pending OpenSSL I/O:
  //   1. ClearOut() - SSL_read() -> emit decrypted data to JS
  //   2. ClearIn()  - SSL_write() pending cleartext
  //   3. EncOut()   - read enc_out_ BIO -> send via endpoint UDP
  //   4. UpdateTimer() - schedule retransmit timer if needed
  void Cycle();

  // Run the first flight. Separate from creation because nothing a session
  // reports has anywhere to go until its JavaScript wrapper is in place: the
  // callback dispatch reaches the wrapper through the handle, and a session
  // still being constructed has no wrapper attached. The server emits its new
  // session and then starts it; the client's wrapper calls this once it is
  // built. Repeat calls do nothing.
  void Start();

  // Start() for a server session promoted from a pending handshake, which is
  // suspended at the ClientHello that should carry the cookie back. Under
  // DTLS 1.3 the cookie is in that ClientHello, so the session can be
  // announced before the handshake resumes and OpenSSL writes the server's
  // first flight. The listen() callback then runs before that flight, as it
  // does under DTLS 1.2, and anything it sets, such as session.mtu, applies
  // to it.
  void StartPromoted();

 private:
  // Read decrypted application data from OpenSSL and emit to JS.
  void ClearOut();

  // Flush encrypted data from enc_out_ BIO and send via the endpoint.
  void EncOut();

  // Update the DTLS retransmission timer based on OpenSSL's timeout.
  void UpdateTimer();

 public:
  // OpenSSL keylog callback. Registered once per SSL_CTX by DTLSContext; it
  // resolves the session from the SSL and does nothing unless that session has
  // a keylog listener.
  static void SSLKeylogCallback(const SSL* ssl, const char* line);

  // OpenSSL retransmission timer callback, installed on every session's SSL.
  // |previous_us| is the timeout that just expired, or 0 when a flight starts
  // a fresh timer; the return value is the next timeout. Runs inside OpenSSL
  // and touches nothing but the session's record of the current flight and
  // the timeout the next one starts at.
  static unsigned int RetransmitTimerCallback(SSL* ssl,
                                              unsigned int previous_us);

  // OpenSSL message callback, installed on every session's SSL. Counts the
  // KeyUpdate messages sent and received and the records counted against
  // the AEAD usage limits; nothing reaches JavaScript.
  static void SSLMsgCallback(int write_p,
                             int version,
                             int content_type,
                             const void* buf,
                             size_t len,
                             SSL* ssl,
                             void* arg);

  // Hold an exception thrown by a callback that ran inside the handshake, to
  // be emitted once SSL_do_handshake() has returned. Emitting it there and
  // then would mean running JavaScript -- and draining the tick queue -- in
  // the middle of OpenSSL's state machine, which is what calling the
  // callback with Call() rather than MakeCallback() set out to avoid.
  void SetPendingError(v8::Local<v8::Value> error);

  // Retain a context chosen by the SNI callback. Entries in an sni map are
  // owned by the context holding the map, but one returned from a callback
  // has no other owner: SSL_set_SSL_CTX() references the SSL_CTX and not the
  // DTLSContext wrapping it, and callbacks reached later in the handshake
  // find their configuration through that wrapper.
  void SetSNIContext(DTLSContext* context);

 private:
  bool HandshakeDeadlineExpired() const;
  void EmitHandshakeTimeout();

  // The idle timeout. A record from the peer that authenticates once the
  // handshake has completed is activity, and NoteAuthenticatedRecord() is
  // called for each; nothing else is -- not what this side sends, and not a
  // datagram that fails to decrypt or is dropped as a replay, which anyone
  // who can send to this port could produce. IdleDeadline() is when the
  // session closes without more, in loop time (uv_now()), or 0 when no idle
  // timeout applies: none was set, the handshake has not completed, or the
  // session is closing.
  void NoteAuthenticatedRecord();
  uint64_t IdleDeadline() const;
  bool IdleDeadlineExpired() const;

  // The peer's chain verification result, with "no certificate, and none was
  // needed" (PSK) told apart from "a certificate that verified". Shared by
  // session.authorizationError and the gate below so the two agree.
  long PeerVerifyResult() const;  // NOLINT(runtime/int)

  // Refuse a completed handshake whose peer was never verified, emitting the
  // error. True to carry on. Exists for resumption, which skips verification
  // and restores the result from the session being resumed, so the verify
  // mode has nothing to act on.
  bool PeerVerificationPassed();

  // Emit a callback to JS via the endpoint's callback dispatch.
  v8::MaybeLocal<v8::Value> EmitCallback(int cb_index,
                                         int argc,
                                         v8::Local<v8::Value>* argv);

  // As EmitCallback, but a plain Call() rather than MakeCallback(): for
  // callbacks OpenSSL invokes from inside its own state machine, where
  // draining the microtask and tick queues would run user code in the middle
  // of a transition.
  v8::MaybeLocal<v8::Value> CallCallback(int cb_index,
                                         int argc,
                                         v8::Local<v8::Value>* argv);

  // Everything Cycle() does between taking and releasing the reentrancy
  // guard. Split out so the guard and the pending-error drain happen on every
  // path out, rather than at each return.
  void CycleInner();

  // Emit an exception captured from a callback that ran inside OpenSSL.
  void EmitPendingError();

  // Emit a failure to put a record on the wire.
  void EmitSendError();

  // Emit a new resumable session reported by OnNewSessionTicket().
  void EmitSessionTicket();

  // Report that the update started by UpdateKey() has completed.
  void EmitKeyUpdate();

  // Send a KeyUpdate the peer asked for (update_requested) now rather than
  // with the next application data record.
  void AnswerKeyUpdateRequest();

  // Whether anything this side has sent -- the last flight of the handshake,
  // or a KeyUpdate -- is still to be acknowledged.
  bool HasUnacknowledgedFlight() const;

  // Whether a KeyUpdate can be started now, or has to wait.
  bool CanStartKeyUpdate() const;

  // Start the KeyUpdate that an UpdateKey() could not start at once, once
  // CanStartKeyUpdate().
  void StartDeferredKeyUpdate();

  // Server: send the second DTLS 1.3 session ticket once the first has been
  // acknowledged.
  void SendSecondTicket();

  // Set confidentiality_limit_ and integrity_limit_ for the negotiated
  // cipher once the handshake has completed.
  void SetUsageLimits();

  // Records this session has rejected under its current receiving keys.
  uint64_t CurrentRejections() const;

  // The usage limit a session has reached, if any; integrity first, since
  // a session under attack should say so. The confidentiality limit counts
  // as reached one record short of it, which leaves that record for the
  // close_notify.
  enum class UsageLimit { kNone, kIntegrity, kConfidentiality };
  UsageLimit ReachedUsageLimit() const;
  uint64_t ConfidentialityCutoff() const;

  // The error a session fails with at a usage limit:
  // ERR_DTLS_INTEGRITY_LIMIT or ERR_DTLS_CONFIDENTIALITY_LIMIT.
  std::string UsageLimitMessage(UsageLimit limit) const;
  v8::Local<v8::Object> UsageLimitException(UsageLimit limit) const;

  // Whether a usage limit, or the point at which this side starts an
  // automatic key update, has been reached.
  bool UsageLimitDue() const;

  // Act on the AEAD usage limits: start an automatic key update when a
  // DTLS 1.3 session nears one, and fail the session when one is reached.
  // False if the session failed and has been torn down.
  bool CheckUsageLimits();

  // Write application data held by Send() while a KeyUpdate was awaiting its
  // ACK. False if the session failed and has been torn down.
  bool FlushDeferredSends();

  // Hold application data for FlushDeferredSends(). Throws and returns false
  // if that would exceed kMaxDeferredSendBytes.
  bool DeferSend(const uint8_t* data, size_t len);

  // Hand a newly validated session to the endpoint, which emits it to
  // JavaScript, then deliver the keylog lines derived before that.
  void Announce();
  void FlushEarlyKeylog();
  void DiscardEarlyKeylog();
  bool ValidationDeadlineExpired() const;

  BaseObjectWeakPtr<DTLSEndpoint> endpoint_;
  ncrypto::SSLPointer ssl_;

  // Memory BIOs: encrypted data flows through these.
  // enc_in_: network datagrams written here -> SSL_read() extracts cleartext
  // enc_out_: SSL_write() puts ciphertext here -> we read and send via UDP
  BIO* enc_in_ = nullptr;
  BIO* enc_out_ = nullptr;

  TimerWrapHandle retransmit_timer_;

  SocketAddress remote_address_;
  bool is_server_;
  bool started_ = false;
  bool handshake_complete_ = false;
  bool closed_ = false;
  bool destroyed_ = false;
  int cycle_depth_ = 0;
  bool address_validated_ = true;
  bool announced_ = true;

  // Client: the resumable session session.session reports, and those not
  // yet reported to session.onsessionticket. Copies, taken as OpenSSL hands
  // each over, rather than the connection's own session: a ticket can arrive
  // before the ACK that completes the handshake, and on completing it OpenSSL
  // retires the connection's session as the one just used
  // (tls_finish_handshake() in statem_lib.c), which by then is the ticket's,
  // marking it as not resumable.
  ncrypto::SSLSessionPointer ticket_;
  std::vector<ncrypto::SSLSessionPointer> pending_tickets_;

  // Server: whether OpenSSL sent a ticket as the handshake completed, and
  // whether SendSecondTicket() has another to send.
  bool first_ticket_sent_ = false;
  bool second_ticket_due_ = false;

  // The handshake message_seq of the last KeyUpdate counted as sent. OpenSSL
  // reports a retransmission through the message callback exactly as it does
  // the first transmission, and the sequence number is what tells them apart.
  bool key_update_sent_ = false;
  uint16_t key_update_seq_ = 0;

  // An UpdateKey() that has not completed: its KeyUpdate has not been
  // acknowledged, or it requested the peer's and that has not arrived.
  bool key_update_pending_ = false;
  // The KeyUpdate type (SSL_KEY_UPDATE_*) that UpdateKey() could not start
  // yet, or SSL_KEY_UPDATE_NONE; see StartDeferredKeyUpdate().
  int deferred_key_update_ = SSL_KEY_UPDATE_NONE;
  bool awaiting_peer_key_update_ = false;

  // AEAD usage limits (RFC 9147 section 4.5.3), from SetUsageLimits(); 0
  // for none. The confidentiality limit is on the records protected with one
  // key, the integrity limit on the records that fail authentication under
  // one key.
  uint64_t confidentiality_limit_ = 0;
  uint64_t integrity_limit_ = 0;
  // From the endpoint's ccm8IntegrityLimit option, when the session is
  // created.
  uint64_t ccm8_integrity_limit_ = 128;
  // Counted from the message callback once the handshake has completed.
  // records_protected_ is the records this session has written under its
  // current sending keys. records_seen_ is the protected records it has
  // read a header for under its current receiving keys and
  // records_authenticated_ those of them that decrypted; OpenSSL discards
  // the rest without reporting them, so the difference is the rejections.
  // rejected_before_ carries the rejections under earlier receiving keys for
  // sessionStats.recordsRejected.
  bool count_records_ = false;
  uint64_t records_protected_ = 0;
  uint64_t records_seen_ = 0;
  uint64_t records_authenticated_ = 0;
  uint64_t rejected_before_ = 0;
  // A key update CheckUsageLimits() started that has not completed. An
  // UpdateKey() made meanwhile completes with it.
  bool auto_key_update_ = false;

  // Application data accepted by Send() while OpenSSL would not write it,
  // in order, and its total size.
  std::deque<std::vector<uint8_t>> deferred_sends_;
  size_t deferred_send_bytes_ = 0;

  // Absolute time by which an unannounced session must validate its peer, or
  // 0 once it has. Short and separate from the handshake deadline: a session
  // here has been handed a ClientHello but not shown to hold the address.
  uint64_t validation_deadline_ = 0;

  // Keylog lines produced before the session was announced. Under DTLS 1.3
  // the handshake secrets are derived while the cookie-bearing ClientHello is
  // processed, before JavaScript has had a chance to attach a listener.
  // Delivered after the announcement if one was attached, and cleansed
  // either way.
  std::vector<std::string> early_keylog_;

  v8::Global<v8::Value> pending_error_;

  // First libuv error from sending a record, or 0. Reported once Cycle() is
  // done rather than from inside the send loop, which runs while the SSL is
  // mid-flight.
  int send_error_ = 0;

  // Absolute time by which the handshake must finish, or 0 for no limit.
  //
  // OpenSSL already gives up on its own, but only after DTLS1_TMO_ALERT_COUNT
  // retransmits on a doubling backoff capped at 60s -- measured at roughly
  // eight minutes with the default 1s start, which is a long time to hold a
  // slot against maxSessions.
  // This bounds it without touching the retransmission schedule, which has to
  // stay as it is: compressing it to force earlier failure would cause
  // spurious retransmits on exactly the lossy links DTLS is for. Whichever
  // limit trips first ends the handshake.
  uint64_t handshake_deadline_ = 0;

  // The endpoint's idleTimeout in milliseconds, or 0 for none, and the loop
  // time of the last activity (see IdleDeadline()). The idle deadline wakes
  // the retransmission timer, which is armed for it once and then left
  // alone: the peer's records only push the deadline later, so a timer set
  // for the deadline as it stood fires early, if at all, and re-arms for what
  // remains. idle_armed_ is whether the timer is running for that reason, so
  // that UpdateTimer(), which runs after every datagram, does not restart it
  // each time.
  uint64_t idle_timeout_ = 0;
  uint64_t last_activity_ = 0;
  bool idle_armed_ = false;

  // First retransmission timeout of a flight in microseconds until a round
  // trip has been measured: the initialRetransmitTimeout option, or 1 second.
  // See RetransmitTimerCallback().
  unsigned int initial_retransmit_us_ = 1000000;
  // What the next flight's timer starts at once a flight has completed (RFC
  // 9147 section 5.8.2): 1.5 times the round trip of a flight that completed
  // without being retransmitted, or the backed-off timeout of one that was.
  // 0 until then.
  unsigned int next_retransmit_us_ = 0;
  // The flight whose timer is running: when it started (uv_hrtime()), or 0
  // if none is or it can no longer be measured; whether it has been
  // retransmitted; and its current timeout.
  uint64_t flight_started_ns_ = 0;
  bool flight_retransmitted_ = false;
  unsigned int flight_timeout_us_ = 0;
  // The timeout a new flight's timer starts at.
  unsigned int FlightStartTimeout() const {
    return next_retransmit_us_ != 0 ? next_retransmit_us_
                                    : initial_retransmit_us_;
  }
  // The flight whose timer was running is complete: learn from it what the
  // next one starts at.
  void FlightCompleted();

  // The MTU last given to SSL_set_mtu(). OpenSSL has no getter for it.
  uint32_t mtu_ = 0;

  // The context this session was created from, kept alive for as long as the
  // session is. SSL_new() takes a reference to the SSL_CTX but not to the
  // DTLSContext wrapping it, and callbacks reached from the handshake find
  // their configuration through that wrapper. An endpoint holds its server
  // context, but nothing held a client's: it became garbage the moment
  // connect() returned, and the first client-side callback to look for it
  // read freed memory.
  BaseObjectPtr<DTLSContext> context_;
  BaseObjectPtr<DTLSContext> sni_context_;

  AliasedStruct<DTLSSessionStateData> state_;
  AliasedStruct<DTLSSessionStats> stats_;
};

}  // namespace node::dtls

#endif  // HAVE_OPENSSL && HAVE_DTLS
#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
