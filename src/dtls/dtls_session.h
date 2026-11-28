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
#include "dtls_record.h"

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
  void OnNewSessionTicket() { tickets_pending_++; }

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

 public:
  // The core state machine pump. Processes pending OpenSSL I/O:
  //   1. ClearOut() - SSL_read() -> emit decrypted data to JS
  //   2. ClearIn()  - SSL_write() pending cleartext
  //   3. EncOut()   - read enc_out_ BIO -> send via endpoint UDP
  //   4. UpdateTimer() - schedule retransmit timer if needed
  void Cycle();
  // Server, DTLS 1.3: while OpenSSL waits for the acknowledgement of the
  // KeyUpdate this session answered the client's request with, the records
  // of |data| without any KeyUpdate from the client. See the definition.
  // False if |data| is to be used as it is.
  bool DropPeerKeyUpdates(const uint8_t* data,
                          size_t len,
                          std::vector<uint8_t>* kept);
  // Server, DTLS 1.3: OpenSSL waits for the ACK of a KeyUpdate it sent.
  bool AwaitingKeyUpdateAck() const;
  // Server: the client's KeyUpdate crossed one the server started, and the
  // server cannot get past it; see DropPeerKeyUpdates(). Fails the session
  // and returns true if so.
  bool KeyUpdatesCrossed() const;
  // Server, DTLS 1.3: session tickets that have not been acknowledged; see
  // DropPeerKeyUpdates().
  bool TicketsOutstanding() const;
  bool FailCrossedKeyUpdates();
  // Keep the client's traffic secret from a key log |line| that has one.
  void NotePeerTrafficSecret(const char* line);

  // Run the first flight. Separate from creation because nothing a session
  // reports has anywhere to go until its JavaScript wrapper is in place: the
  // callback dispatch reaches the wrapper through the handle, and a session
  // still being constructed has no wrapper attached. The server emits its new
  // session and then starts it; the client's wrapper calls this once it is
  // built. Repeat calls do nothing.
  void Start();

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

  // OpenSSL message callback, installed on every session's SSL. Counts the
  // KeyUpdate messages sent and received and the records counted against
  // the AEAD usage limits, and tracks the records written for the key
  // update workarounds; nothing reaches JavaScript.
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

  // Client only: once the server has answered an update_requested KeyUpdate,
  // send one more KeyUpdate, without update_requested, so that the server's
  // ACK of it shows that the server has left the state in which a KeyUpdate
  // from the client is fatal. See UpdateKey().
  void ConfirmPeerKeyUpdate();
  // Start the KeyUpdate an UpdateKey() made while OpenSSL was busy left for
  // later, once OpenSSL is done.
  void StartDeferredKeyUpdate();

  // Recover from OpenSSL dropping this session's unacknowledged KeyUpdate
  // from its retransmission queue; see key_update_dropped_.
  void RecoverDroppedKeyUpdate();

  // Send the datagram that carried the dropped KeyUpdate again, on the
  // schedule OpenSSL would have retransmitted it on. False if the session
  // has given up and failed.
  bool ResendKeyUpdate();

  // Send one datagram from EncOut(), adding the ACK this session sent for
  // the peer's latest KeyUpdate in front of it if it carries this session's
  // own KeyUpdate. See anchor_.
  void SendDatagram(const uint8_t* data, size_t len);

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

  // Whether a usage limit, or the point at which a client starts an
  // automatic key update, has been reached.
  bool UsageLimitDue() const;

  // Act on the AEAD usage limits: start an automatic key update when a
  // DTLS 1.3 client nears one, and fail the session when one is reached.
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
  uint32_t tickets_pending_ = 0;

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
  // ConfirmPeerKeyUpdate() is owed.
  bool confirm_due_ = false;

  // DTLS 1.3 after the handshake: every record OpenSSL writes is reported
  // to SSLMsgCallback() before it reaches enc_out_, in the order it reaches
  // it, so EncOut() can tell which datagram carries which kind of record by
  // matching each record header in a datagram against the next one queued
  // here. The header bytes are the ones on the wire, sequence number
  // encryption included.
  struct OutRecord {
    enum class Kind : uint8_t { kOther, kAck, kKeyUpdate };
    uint8_t header[DTLS1_RT_HEADER_LENGTH];
    size_t header_len;
    uint64_t epoch;
    Kind kind;
  };
  bool track_records_ = false;
  std::deque<OutRecord> out_records_;
  // The epoch this session's application records are written under, and the
  // one its latest KeyUpdate went out under (one less, once it is sent).
  // A retransmitted KeyUpdate is written under the epoch it was first sent
  // in, whatever write_epoch_ is by then.
  uint64_t write_epoch_ = 0;
  uint64_t key_update_epoch_ = 0;

  // The ACK this session sent for the peer's latest KeyUpdate, and the epoch
  // it was written under. Every datagram carrying a KeyUpdate of this
  // session's written under the same epoch has it added in front. An
  // OpenSSL 4.1 server that is waiting for the ACK of its own KeyUpdate ends
  // the session on any other handshake message, so a KeyUpdate that reached
  // it ahead of the ACK -- the ACK lost, or overtaken -- would end the
  // session; carried in the same datagram, ahead of the KeyUpdate, the ACK
  // is always processed first. If the peer already has it, the copy is
  // discarded as a replay. capture_anchor_ is set when a peer KeyUpdate has
  // been processed and the ACK for it is still to be written.
  bool capture_anchor_ = false;
  std::vector<uint8_t> anchor_;
  uint64_t anchor_epoch_ = 0;

  // This session's latest KeyUpdate has been sent and the peer is not yet
  // known to have it: no ACK listing a record of its epoch has arrived, nor
  // (when it requested the peer's) the peer's answer.
  bool key_update_unproven_ = false;
  // The datagrams that last carried that KeyUpdate, as sent: the KeyUpdate's
  // own last, preceded by anchor_datagrams_ if it had any.
  std::vector<std::vector<uint8_t>> key_update_datagrams_;
  // Datagrams that go out, each on its own, ahead of every datagram that
  // carries this session's current KeyUpdate: those that carried a KeyUpdate
  // OpenSSL dropped, when the current one was sent to recover it. Kept in
  // separate datagrams because OpenSSL reads only DTLS1_RT_HEADER_LENGTH
  // bytes of a record before discarding it for an epoch it does not know,
  // so whatever follows such a record in the same datagram is misparsed and
  // lost; a peer that already has an old KeyUpdate no longer knows its epoch
  // once it has moved two past it. Records of one epoch can share a
  // datagram, which is how anchor_ travels with the KeyUpdate.
  std::vector<std::vector<uint8_t>> anchor_datagrams_;
  bool recovering_ = false;
  // OpenSSL stops its retransmission timer whenever it finishes reading a
  // new post-handshake message, and stopping it empties the retransmission
  // queue (dtls1_stop_timer() in d1_lib.c, called from read_state_machine()
  // in statem.c). A NewSessionTicket or KeyUpdate that arrives while this
  // session's KeyUpdate awaits its ACK therefore stops OpenSSL resending the
  // KeyUpdate, and stops it waiting for the ACK (openssl/openssl#32878). If
  // the KeyUpdate was lost, the peer goes on reading the old epoch and
  // discards everything this session sends after it. Set when that happens
  // and the peer is not known to have the KeyUpdate.
  bool key_update_dropped_ = false;
  // ResendKeyUpdate()'s schedule: when it is next due (ms, uv_hrtime based,
  // 0 for not at all), the interval after that, and how often it has run.
  uint64_t resend_deadline_ = 0;
  uint64_t resend_interval_ = 0;
  int resend_count_ = 0;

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

  // Server, DTLS 1.3: the client's current application traffic secret, from
  // the key log, for DropPeerKeyUpdates().
  DTLSRecordReader peer_records_;
  // One more than sessionStats.retransmitCount when, while the server waited
  // for the ACK of its KeyUpdate, an ACK arrived with the client's next
  // keys; 0 if none has. See KeyUpdatesCrossed().
  uint64_t crossing_mark_ = 0;
  // One more than sessionStats.retransmitCount when the server first dropped
  // a client KeyUpdate because its tickets were unacknowledged; 0 if it has
  // not. KeyUpdates are let through once a retransmission has passed it.
  uint64_t ticket_hold_mark_ = 0;

  v8::Global<v8::Value> pending_error_;

  // First libuv error from sending a record, or 0. Reported once Cycle() is
  // done rather than from inside the send loop, which runs while the SSL is
  // mid-flight.
  int send_error_ = 0;

  // Absolute time by which the handshake must finish, or 0 for no limit.
  //
  // OpenSSL already gives up on its own, but only after DTLS1_TMO_ALERT_COUNT
  // retransmits on a doubling backoff capped at 60s -- measured at roughly
  // eight minutes, which is a long time to hold a slot against maxSessions.
  // This bounds it without touching the retransmission schedule, which has to
  // stay as it is: compressing it to force earlier failure would cause
  // spurious retransmits on exactly the lossy links DTLS is for. Whichever
  // limit trips first ends the handshake.
  uint64_t handshake_deadline_ = 0;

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
