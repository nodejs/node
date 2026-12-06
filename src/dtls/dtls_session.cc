#include "dtls_session.h"
#include "dtls.h"
#include "dtls_endpoint.h"

#if HAVE_OPENSSL && HAVE_DTLS

#include <aliased_struct-inl.h>
#include <async_wrap-inl.h>
#include <base_object-inl.h>
#include <crypto/crypto_common.h>
#include <crypto/crypto_x509.h>
#include <env-inl.h>
#include <memory_tracker-inl.h>
#include <node_buffer.h>
#include <node_errors.h>
#include <node_sockaddr-inl.h>
#include <timer_wrap-inl.h>
#include <util-inl.h>

#include <openssl/err.h>
#include <openssl/srtp.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstring>

namespace node {

using ncrypto::MarkPopErrorOnReturn;
using v8::ArrayBuffer;
using v8::ArrayBufferView;
using v8::Context;
using v8::Function;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Isolate;
using v8::Local;
using v8::MaybeLocal;
using v8::Number;
using v8::Object;
using v8::Uint32;
using v8::Uint8Array;
using v8::Value;

namespace dtls {

// The session state "indices" are byte offsets into DTLSSessionStateData,
// accessed from JS via a DataView. Pin them to the actual struct layout, as
// the endpoint state already does, so adding or reordering a field cannot
// silently point JS at the wrong byte.
static_assert(IDX_SESSION_STATE_HANDSHAKING ==
              offsetof(DTLSSessionStateData, handshaking));
static_assert(IDX_SESSION_STATE_OPEN == offsetof(DTLSSessionStateData, open));
static_assert(IDX_SESSION_STATE_CLOSING ==
              offsetof(DTLSSessionStateData, closing));
static_assert(IDX_SESSION_STATE_DESTROYED ==
              offsetof(DTLSSessionStateData, destroyed));
static_assert(IDX_SESSION_STATE_HAS_MESSAGE_LISTENER ==
              offsetof(DTLSSessionStateData, has_message_listener));
static_assert(IDX_SESSION_STATE_HAS_KEYLOG_LISTENER ==
              offsetof(DTLSSessionStateData, has_keylog_listener));
static_assert(IDX_SESSION_STATE_COUNT == sizeof(DTLSSessionStateData));

namespace {
// Format the OpenSSL error queue into a human readable message.
//
// The most recently queued entry is rendered and the queue is left alone for
// the enclosing MarkPopErrorOnReturn to unwind.
//
// Peeked at the top rather than taken from the bottom. ERR_get_error() pops
// the oldest entry in the whole queue, which is not necessarily one of ours:
// MarkPopErrorOnReturn records a position to unwind to, it does not empty the
// queue on the way in, so anything already there is below the mark and comes
// out first. An SSL_ERROR_SSL means this operation queued at least one entry,
// and the newest is certainly it.
//
// An SSL_ERROR_SSL can also be reported with nothing queued --
// ERR_error_string_n() renders 0 as "error:00000000:lib(0)::reason(0)", which
// tells nobody anything -- so fall back to a description of the SSL error
// code instead.
std::string FormatSSLError(int ssl_err) {
  unsigned long last = ERR_peek_last_error();  // NOLINT(runtime/int)
  if (last != 0) {
    char buf[256];
    ERR_error_string_n(last, buf, sizeof(buf));
    return buf;
  }
  switch (ssl_err) {
    case SSL_ERROR_SYSCALL:
      return "DTLS I/O error";
    case SSL_ERROR_ZERO_RETURN:
      return "DTLS connection closed by peer";
    default:
      return "DTLS protocol error";
  }
}

// Discard what the failed operation queued once FormatSSLError() has read
// it, before the error is reported to JavaScript. Cycle()'s
// MarkPopErrorOnReturn would discard it too, but only on the way out, and the
// error callback -- with every promise reaction and microtask it triggers --
// runs before that, on a thread whose queue still held the spent entries.
// Popping to Cycle()'s mark and setting a new one leaves that
// MarkPopErrorOnReturn a mark to unwind to for the rest of the cycle.
void DiscardReportedErrors() {
  ERR_pop_to_mark();
  ERR_set_mark();
}
}  // namespace

DTLSSession::DTLSSession(Environment* env,
                         Local<Object> wrap,
                         DTLSEndpoint* endpoint,
                         ncrypto::SSLPointer ssl,
                         BIO* enc_in,
                         BIO* enc_out,
                         const SocketAddress& remote,
                         bool is_server)
    : AsyncWrap(env, wrap, PROVIDER_DTLS_SESSION),
      endpoint_(endpoint),
      ssl_(std::move(ssl)),
      enc_in_(enc_in),
      enc_out_(enc_out),
      retransmit_timer_(env,
                        [this] {
                          if (destroyed_) return;
                          // Keep ourselves alive across the callback: emitting
                          // an error or running Cycle() below can synchronously
                          // destroy this session, and this timer lives on it.
                          BaseObjectPtr<DTLSSession> strong_ref{this};
                          // As for a received datagram (see
                          // DTLSEndpoint::OnRecv()): drain what JavaScript
                          // run inside OpenSSL queued once it has returned.
                          HandleScope handle_scope(this->env()->isolate());
                          InternalCallbackScope callback_scope(this);
                          MarkPopErrorOnReturn mark_pop_error_on_return;

                          // Nothing to report for a peer that never proved
                          // it holds its address.
                          if (!announced_ && ValidationDeadlineExpired()) {
                            Destroy();
                            return;
                          }

                          // The deadline is checked before retransmitting, so
                          // an expired handshake stops rather than sends once
                          // more.
                          if (HandshakeDeadlineExpired()) {
                            EmitHandshakeTimeout();
                            return;
                          }

                          // A dropped KeyUpdate being resent shares the
                          // timer; OpenSSL's own schedule is left alone
                          // unless it is due.
                          if (resend_deadline_ != 0 &&
                              uv_hrtime() / 1000000 >= resend_deadline_) {
                            if (!ResendKeyUpdate()) return;
                            struct timeval tv;
                            if (!DTLSv1_get_timeout(ssl_.get(), &tv) ||
                                tv.tv_sec != 0 || tv.tv_usec != 0) {
                              UpdateTimer();
                              return;
                            }
                          }

                          DTLS_STAT_INCREMENT(DTLSSessionStats,
                                              retransmit_count);
                          if (FailCrossedKeyUpdates()) return;
                          int ret = DTLSv1_handle_timeout(ssl_.get());
                          if (ret < 0) {
                            // OpenSSL gave up first, having exhausted its own
                            // retransmit budget.
                            EmitHandshakeTimeout();
                            return;
                          }
                          Cycle();
                        }),
      remote_address_(remote),
      is_server_(is_server),
      state_(env->isolate()),
      stats_(env->isolate()) {
  // Both creation paths pass the endpoint that owns the session. The MTU is
  // read from it unconditionally below, so a null one was never survivable
  // and testing for it here only made it look as though it were.
  CHECK_NOT_NULL(endpoint);
  MakeWeak();
  DTLS_STAT_RECORD_TIMESTAMP(DTLSSessionStats, created_at);

  if (endpoint->handshake_timeout() > 0) {
    handshake_deadline_ = uv_hrtime() / 1000000 + endpoint->handshake_timeout();
  }
  ccm8_integrity_limit_ = endpoint->ccm8_integrity_limit();
  retransmit_timer_.Unref();

  // Update shared state.
  state_->handshaking = 1;
  state_->open = 0;

  // Store this session in SSL app data for callbacks.
  SSL_set_app_data(ssl_.get(), this);

  // Set the MTU on the SSL object.
  SSL_set_mtu(ssl_.get(), endpoint->mtu());

  // Set on the SSL rather than the SSL_CTX so that it holds for every session
  // whichever way the SSL was made, and survives an SNI callback swapping the
  // SSL_CTX.
  SSL_set_msg_callback(ssl_.get(), SSLMsgCallback);
}

DTLSSession::~DTLSSession() = default;

Local<FunctionTemplate> DTLSSession::GetConstructorTemplate(Environment* env) {
  auto tmpl = env->dtls_session_constructor_template();
  if (tmpl.IsEmpty()) {
    Isolate* isolate = env->isolate();
    tmpl = NewFunctionTemplate(isolate, New);
    tmpl->SetClassName(FIXED_ONE_BYTE_STRING(isolate, "DTLSSession"));
    tmpl->InstanceTemplate()->SetInternalFieldCount(
        AsyncWrap::kInternalFieldCount);

    SetProtoMethod(isolate, tmpl, "send", DoSend);
    SetProtoMethod(isolate, tmpl, "close", DoClose);
    SetProtoMethod(isolate, tmpl, "destroy", DoDestroy);
    SetProtoMethod(isolate, tmpl, "getState", GetState);
    SetProtoMethod(isolate, tmpl, "getStats", GetStats);
    SetProtoMethod(isolate, tmpl, "getRemoteAddress", GetRemoteAddress);
    SetProtoMethod(isolate, tmpl, "getProtocol", GetProtocol);
    SetProtoMethod(isolate, tmpl, "getCipher", GetCipher);
    SetProtoMethod(isolate, tmpl, "getPeerCertificate", GetPeerCertificate);
    SetProtoMethod(
        isolate, tmpl, "getPeerX509Certificate", GetPeerX509Certificate);
    SetProtoMethod(isolate, tmpl, "getALPNProtocol", GetALPNProtocol);
    SetProtoMethod(isolate, tmpl, "exportKeyingMaterial", ExportKeyingMaterial);
    SetProtoMethod(isolate, tmpl, "getSRTPProfile", GetSRTPProfile);
    SetProtoMethod(isolate, tmpl, "getServername", GetServername);
    SetProtoMethod(isolate, tmpl, "getSession", GetSession);
    SetProtoMethod(isolate, tmpl, "wasReused", WasReused);
    SetProtoMethod(isolate, tmpl, "getVerifyError", GetVerifyError);
    SetProtoMethod(isolate, tmpl, "start", DoStart);
    SetProtoMethod(isolate, tmpl, "updateKey", DoUpdateKey);

    env->set_dtls_session_constructor_template(tmpl);
  }
  return tmpl;
}

void DTLSSession::InitPerContext(Local<Object> target,
                                 Local<Context> context,
                                 Environment* env) {
  SetConstructorFunction(context,
                         target,
                         "DTLSSession",
                         GetConstructorTemplate(env),
                         SetConstructorFunctionFlag::NONE);
}

void DTLSSession::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);
  registry->Register(DoSend);
  registry->Register(DoClose);
  registry->Register(DoDestroy);
  registry->Register(GetState);
  registry->Register(GetStats);
  registry->Register(GetRemoteAddress);
  registry->Register(GetProtocol);
  registry->Register(GetCipher);
  registry->Register(GetPeerCertificate);
  registry->Register(GetPeerX509Certificate);
  registry->Register(GetALPNProtocol);
  registry->Register(ExportKeyingMaterial);
  registry->Register(GetSRTPProfile);
  registry->Register(GetServername);
  registry->Register(GetVerifyError);
  registry->Register(GetSession);
  registry->Register(WasReused);
  registry->Register(DoStart);
  registry->Register(DoUpdateKey);
  registry->Register(SetAeadLimitsForTesting);
}

BaseObjectPtr<DTLSSession> DTLSSession::Create(
    Environment* env,
    DTLSEndpoint* endpoint,
    DTLSContext* context,
    const SocketAddress& remote,
    bool is_server,
    const char* servername,
    const char* verify_host,
    bool verify_is_ip,
    const ncrypto::Buffer<const unsigned char>& resume) {
  // Create the SSL object.
  SSL* ssl_raw = SSL_new(context->ssl_ctx());
  if (ssl_raw == nullptr) {
    THROW_ERR_CRYPTO_OPERATION_FAILED(env, "SSL_new failed");
    return {};
  }
  context->BindToSSL(ssl_raw);

  ncrypto::SSLPointer ssl(ssl_raw);

  // Create memory BIOs for encrypted data I/O.
  // Both must preserve datagram boundaries. OpenSSL's DTLS record layer
  // assumes a read returns exactly one datagram (see the isdtls branch of
  // tls_default_read_n()), and its write path emits one BIO_write per record,
  // each sized to fit SSL_set_mtu(). BIO_s_dgram_mem() honours both, already
  // reports "empty" as a retry -- so no BIO_set_mem_eof_return() is needed --
  // and grows on write.
  auto enc_in = ncrypto::BIOPointer::New(BIO_s_dgram_mem());
  auto enc_out = ncrypto::BIOPointer::New(BIO_s_dgram_mem());
  if (!enc_in || !enc_out) {
    THROW_ERR_CRYPTO_OPERATION_FAILED(env, "BIO_new failed");
    return {};
  }

  // Associate BIOs with the SSL object. SSL_set_bio takes ownership.
  BIO* enc_in_raw = enc_in.release();
  BIO* enc_out_raw = enc_out.release();
  SSL_set_bio(ssl.get(), enc_in_raw, enc_out_raw);

  // Set the MTU (since we use SSL_OP_NO_QUERY_MTU).
  SSL_set_mtu(ssl.get(), endpoint->mtu());

  // Set the handshake direction.
  if (is_server) {
    SSL_set_accept_state(ssl.get());
  } else {
    SSL_set_connect_state(ssl.get());

    // Offer a previous session for resumption. Like SNI this has to happen
    // before Start() emits the ClientHello, since the session id and ticket
    // ride in it.
    //
    // A session that OpenSSL rejects is not an error: it falls back to a full
    // handshake, which is what an expired or unknown ticket should do. Only a
    // blob that will not parse is worth reporting, and that is the caller
    // handing over something that is not a session at all.
    //
    // This also copies the recorded verification result onto the connection,
    // where a resumed handshake leaves it: PeerVerificationPassed() is what
    // stops it standing in for verification that never ran.
    if (resume.len > 0) {
      const unsigned char* p = resume.data;
      ncrypto::SSLSessionPointer sess(d2i_SSL_SESSION(nullptr, &p, resume.len));
      if (!sess) {
        THROW_ERR_CRYPTO_OPERATION_FAILED(env,
                                          "Failed to parse resumed session");
        return {};
      }
      // Failure here also just means no resumption, so it is not fatal.
      USE(SSL_set_session(ssl.get(), sess.get()));
    }

    // Configure SNI and peer identity verification BEFORE the handshake
    // starts. Start() emits the ClientHello and is called as soon as the
    // JavaScript wrapper is built, so anything that must appear in that
    // flight (SNI) has to be set here rather than via a post-construction
    // setter.
    if (servername != nullptr && servername[0] != '\0') {
      if (!SSL_set_tlsext_host_name(ssl.get(), servername)) {
        THROW_ERR_CRYPTO_OPERATION_FAILED(env,
                                          "Failed to set servername (SNI)");
        return {};
      }
    }

    // When identity verification is requested, bind the expected peer name
    // (or IP) into the verification parameters. Combined with the context's
    // SSL_VERIFY_PEER mode this makes a name mismatch fail the handshake,
    // rather than accepting any certificate that merely chains to a trusted
    // CA. A failure to configure it is fatal: proceeding would silently skip
    // the identity check.
    if (verify_host != nullptr && verify_host[0] != '\0') {
      if (verify_is_ip) {
        if (!X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl.get()),
                                           verify_host)) {
          THROW_ERR_CRYPTO_OPERATION_FAILED(
              env, "Failed to set peer IP address for verification");
          return {};
        }
      } else {
        SSL_set_hostflags(ssl.get(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (!SSL_set1_host(ssl.get(), verify_host)) {
          THROW_ERR_CRYPTO_OPERATION_FAILED(
              env, "Failed to set peer hostname for verification");
          return {};
        }
      }
    }
  }

  // Create the JS wrapper object.
  Local<FunctionTemplate> tmpl = GetConstructorTemplate(env);
  Local<Object> obj;
  if (!tmpl->InstanceTemplate()->NewInstance(env->context()).ToLocal(&obj)) {
    return {};
  }

  auto session = MakeBaseObject<DTLSSession>(env,
                                             obj,
                                             endpoint,
                                             std::move(ssl),
                                             enc_in_raw,
                                             enc_out_raw,
                                             remote,
                                             is_server);
  if (session) {
    // Hold the context. Nothing else does, for a client.
    session->context_ = BaseObjectPtr<DTLSContext>(context);
  }

  return session;
}

BaseObjectPtr<DTLSSession> DTLSSession::CreateFromSSL(
    Environment* env,
    DTLSEndpoint* endpoint,
    DTLSContext* context,
    ncrypto::SSLPointer ssl,
    BIO* enc_in,
    BIO* enc_out,
    const SocketAddress& remote) {
  Local<FunctionTemplate> tmpl = GetConstructorTemplate(env);
  Local<Object> obj;
  if (!tmpl->InstanceTemplate()->NewInstance(env->context()).ToLocal(&obj)) {
    return {};
  }

  auto session = MakeBaseObject<DTLSSession>(env,
                                             obj,
                                             endpoint,
                                             std::move(ssl),
                                             enc_in,
                                             enc_out,
                                             remote,
                                             true /* is_server */);
  if (session) {
    // The SSL was created from this context by the endpoint, before the
    // session existed, so bind it here. Held for the same reason the client
    // path holds it: the SSL references the SSL_CTX, but nothing references
    // the wrapper whose ex_data slot the PSK callbacks resolve through.
    context->BindToSSL(session->ssl_.get());
    session->context_ = BaseObjectPtr<DTLSContext>(context);
  }
  return session;
}

void DTLSSession::New(const FunctionCallbackInfo<Value>& args) {
  // Sessions are created internally via DTLSSession::Create,
  // not directly from JS.
  CHECK(args.IsConstructCall());
}

void DTLSSession::Receive(const uint8_t* data, size_t len) {
  if (destroyed_ || closed_) return;

  MarkPopErrorOnReturn mark_pop_error_on_return;

  std::vector<uint8_t> kept;
  bool dropped = DropPeerKeyUpdates(data, len, &kept);
  if (FailCrossedKeyUpdates()) return;
  if (dropped) {
    // Nothing else in it.
    if (kept.empty()) return;
    data = kept.data();
    len = kept.size();
  }

  // Write the encrypted datagram into enc_in_ BIO.
  int written = BIO_write(enc_in_, data, len);
  if (written <= 0) return;

  // Run the state machine.
  Cycle();
}

bool DTLSSession::AwaitingKeyUpdateAck() const {
  return is_server_ && handshake_complete_ && peer_records_.has_secret() &&
         SSL_version(ssl_.get()) == DTLS1_3_VERSION &&
         SSL_get_state(ssl_.get()) == TLS_ST_SW_KEY_UPDATE;
}

bool DTLSSession::TicketsOutstanding() const {
  // After the handshake a server's only handshake messages are its session
  // tickets and its KeyUpdates. With no KeyUpdate in flight -- the state is
  // TLS_ST_OK, not TLS_ST_SW_KEY_UPDATE -- a running retransmission timer
  // means tickets that have not been acknowledged.
  if (!is_server_ || !handshake_complete_ || !peer_records_.has_secret() ||
      SSL_version(ssl_.get()) != DTLS1_3_VERSION ||
      SSL_get_state(ssl_.get()) != TLS_ST_OK) {
    return false;
  }
  struct timeval tv;
  return DTLSv1_get_timeout(ssl_.get(), &tv) == 1;
}

bool DTLSSession::KeyUpdatesCrossed() const {
  // crossing_mark_ is one more than the retransmissions counted when the
  // first ACK the server cannot read arrived.
  return crossing_mark_ != 0 && AwaitingKeyUpdateAck() &&
         stats_.Data()->retransmit_count >= crossing_mark_ + 1;
}

bool DTLSSession::FailCrossedKeyUpdates() {
  if (!KeyUpdatesCrossed()) return false;
  HandleScope handle_scope(env()->isolate());
  Local<Value> str;
  if (ToV8Value(env()->context(),
                "DTLS key updates crossed: the client acknowledged the "
                "server's KeyUpdate with keys the server cannot read yet")
          .ToLocal(&str)) {
    Local<Value> argv[] = {str};
    EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
  }
  Destroy();
  return true;
}

bool DTLSSession::DropPeerKeyUpdates(const uint8_t* data,
                                     size_t len,
                                     std::vector<uint8_t>* kept) {
  // A server that has sent a KeyUpdate accepts nothing but the ACK of it, and
  // ends the session with unexpected_message if a KeyUpdate from the client
  // arrives first (the TLS_ST_SW_KEY_UPDATE case of
  // ossl_statem_server13_read_transition()). A Node.js server only sends one
  // to answer a client's update_requested, and a Node.js client never sends
  // another before the server has acknowledged that it has its answer (see
  // UpdateKey()). A client of another implementation may: RFC 9147 section
  // 8 only has it wait for the acknowledgement of its own previous
  // KeyUpdate, which the server sends ahead of its answer, so a new
  // KeyUpdate can overtake the client's ACK of the answer, or follow an ACK
  // that is lost.
  //
  // Nothing outside a record tells a KeyUpdate from the ACK the server is
  // waiting for: both are protected with the client's current keys. So the
  // server opens the client's records itself, with the secret OpenSSL gave
  // the key log, and leaves out any KeyUpdate before OpenSSL sees it. The
  // client retransmits a KeyUpdate until it is acknowledged, so it comes
  // again once the server can take it. The ACK, application data and
  // anything that does not open go through as they came.
  //
  // The same goes, for another reason, while the server's session tickets
  // are unacknowledged. Reading a KeyUpdate makes OpenSSL empty its
  // retransmission queue, acknowledged or not (openssl/openssl#32878), so
  // a ticket that was lost would never be resent; and the client takes the
  // server's handshake messages in order, so it would hold every later one
  // -- the next ticket, the server's answer to update_requested -- behind
  // the gap for good. The server cannot wait for the ACK itself: having sent
  // its KeyUpdate, an OpenSSL client acknowledges the tickets with its next
  // keys, which the server cannot read until it has taken that KeyUpdate.
  // So it drops the client's KeyUpdates until it has retransmitted the
  // tickets once since the first of them, and then lets the next through.
  const bool waiting = AwaitingKeyUpdateAck();
  if (!waiting) crossing_mark_ = 0;
  const bool tickets = !waiting && TicketsOutstanding();
  if (!tickets) ticket_hold_mark_ = 0;
  const bool holding =
      tickets && (ticket_hold_mark_ == 0 ||
                  stats_.Data()->retransmit_count < ticket_hold_mark_);
  if (!waiting && !holding) return false;

  const SSL_CIPHER* suite = SSL_get_current_cipher(ssl_.get());
  const uint8_t epoch_bits = peer_records_.epoch() & 0x03;
  const uint8_t next_bits = (peer_records_.epoch() + 1) & 0x03;
  DTLSRecordReader next_records;
  bool have_next = false;
  std::vector<DTLSRecordSpan> spans = SplitDTLSRecords(data, len);
  std::vector<uint8_t> plaintext;
  bool dropped = false;
  kept->clear();
  for (const DTLSRecordSpan& span : spans) {
    const uint8_t* record = data + span.offset;
    int content_type = 0;

    // An ACK with the client's next keys: the client has sent a KeyUpdate
    // and moved on to them, as OpenSSL does without waiting for the ACK, and
    // acknowledged the server's KeyUpdate with them. The server cannot read
    // it until it has taken that KeyUpdate, and cannot take that while it
    // waits for the ACK. A client that also resends its KeyUpdate behind a
    // copy of an ACK it sent earlier, with its current keys, as a Node.js
    // client does after a lost ACK, still gets the server out of this, so
    // the session is only failed if that has not happened within two more
    // of the server's retransmissions; see KeyUpdatesCrossed().
    if (waiting && crossing_mark_ == 0 && span.header_len != 0 &&
        (record[0] & 0x03) == next_bits) {
      if (!have_next) {
        have_next = peer_records_.DeriveNext(suite, &next_records);
      }
      if (have_next &&
          next_records.Open(suite,
                            record,
                            span.header_len,
                            span.length,
                            0,
                            &content_type,
                            &plaintext) &&
          content_type == SSL3_RT_ACK) {
        crossing_mark_ = stats_.Data()->retransmit_count + 1;
      }
      OPENSSL_cleanse(plaintext.data(), plaintext.size());
      content_type = 0;
    }

    if (span.header_len != 0 && (record[0] & 0x03) == epoch_bits &&
        peer_records_.Open(suite,
                           record,
                           span.header_len,
                           span.length,
                           records_seen_,
                           &content_type,
                           &plaintext) &&
        content_type == SSL3_RT_HANDSHAKE) {
      // The handshake messages in the record, each behind a 12-byte header
      // whose bytes 9 to 11 are its fragment length.
      bool key_update = false;
      for (size_t off = 0; off + DTLS1_HM_HEADER_LENGTH <= plaintext.size();) {
        if (plaintext[off] == SSL3_MT_KEY_UPDATE) key_update = true;
        off += DTLS1_HM_HEADER_LENGTH + ((plaintext[off + 9] << 16) |
                                         (plaintext[off + 10] << 8) |
                                         plaintext[off + 11]);
      }
      OPENSSL_cleanse(plaintext.data(), plaintext.size());
      if (key_update) {
        dropped = true;
        if (holding && ticket_hold_mark_ == 0) {
          ticket_hold_mark_ = stats_.Data()->retransmit_count + 1;
        }
        continue;
      }
    }
    kept->insert(kept->end(), record, record + span.length);
  }
  return dropped;
}

void DTLSSession::Start() {
  // A datagram can arrive for a server session between the new-session emit
  // and this call, and Receive() runs the pump. Starting again after that is
  // harmless but pointless, and a start() reaching the binding twice should
  // not re-enter the handshake.
  if (started_ || destroyed_) return;
  started_ = true;
  Cycle();
}

void DTLSSession::Cycle() {
  if (destroyed_) return;

  // Everything OpenSSL queues while the pump runs is consumed here (for the
  // error callbacks below) or discarded on the way out. Leaving entries behind
  // would misattribute them to whatever crypto operation runs next on this
  // thread -- including unrelated node:crypto work.
  MarkPopErrorOnReturn mark_pop_error_on_return;

  // Pin a strong reference to ourselves for the duration of the pump. A JS
  // callback dispatched below (message/handshake/error) can synchronously
  // destroy this session, which removes the endpoint's only strong reference
  // and would otherwise free `this` while we are still using ssl_/state_.
  BaseObjectPtr<DTLSSession> strong_ref{this};

  // Prevent infinite recursion.
  if (++cycle_depth_ > 1) {
    cycle_depth_--;
    return;
  }

  CycleInner();
  cycle_depth_--;

  // A callback that ran inside OpenSSL cannot report its own exception, so it
  // parks it and this is the first point where running JavaScript is safe
  // again. CycleInner() reports it itself when the handshake failed, since
  // there it is the more useful error; this covers the case where it did not
  // fail, which is every keylog exception and any PSK or SNI exception the
  // handshake recovered from.
  EmitPendingError();
  EmitSendError();
  EmitSessionTicket();
  EmitKeyUpdate();
}

void DTLSSession::CycleInner() {
  HandleScope handle_scope(env()->isolate());
  Context::Scope context_scope(env()->context());

  // If handshake is not yet complete, drive it forward.
  if (!handshake_complete_) {
    int ret = SSL_do_handshake(ssl_.get());
    int err = ret <= 0 ? SSL_get_error(ssl_.get(), ret) : SSL_ERROR_NONE;

    if (!announced_) {
      if (!address_validated_) {
        // The peer has not shown it can receive at its address, so whatever
        // happened stays here. A bad cookie still gets OpenSSL's
        // illegal_parameter alert, which RFC 9147 section 5.1 requires and
        // which is a handful of bytes; nothing else is sent to an address
        // that may be forged.
        EncOut();
        if (err == SSL_ERROR_SSL) {
          Destroy();
          return;
        }
        UpdateTimer();
        return;
      }
      // Announce before anything else is reported, so the error, handshake
      // and message callbacks below have a wrapper to land on.
      Announce();
      if (destroyed_) return;
    }

    if (ret <= 0) {
      if (err == SSL_ERROR_SSL) {
        std::string message = FormatSSLError(err);
        DiscardReportedErrors();
        // Flush any fatal alert OpenSSL queued for the peer before emitting the
        // error, which tears the session down and detaches the endpoint.
        EncOut();
        // An exception from a callback that ran inside the handshake is the
        // more useful report: OpenSSL only knows the handshake failed, not
        // that user code threw. It is emitted here, at a point where running
        // JavaScript is safe.
        if (!pending_error_.IsEmpty()) {
          Local<Value> argv[] = {pending_error_.Get(env()->isolate())};
          pending_error_.Reset();
          EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
          return;
        }
        Local<Value> str;
        if (ToV8Value(env()->context(), message).ToLocal(&str)) {
          Local<Value> argv[] = {str};
          EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
        }
        return;
      }
      // SSL_ERROR_WANT_READ/WRITE is normal during handshake.
    }
    // Flush any handshake data produced.
    EncOut();

    // Check if handshake just completed.
    if (SSL_is_init_finished(ssl_.get()) && !handshake_complete_) {
      // A resumed handshake carries no Certificate message, so OpenSSL runs
      // no verification and the verify mode has nothing to abort on. What it
      // does instead is restore the result recorded when the session was
      // first established -- SSL_set_session() copies verify_result straight
      // onto the connection, and both it and the peer certificate round-trip
      // through the DER blob. A session authenticated under
      // rejectUnauthorized: false therefore arrives here carrying its
      // original failure alongside a handshake that succeeded, and nothing
      // downstream re-checks it: a caller that asked for a verified peer
      // would be handed one that never verified. node:tls checks
      // verifyError() after a resumption for this reason.
      if (!PeerVerificationPassed()) return;

      handshake_complete_ = true;
      // Epoch 3 carries the first application traffic keys in both
      // directions; each KeyUpdate a side sends moves its writes on by one.
      if (SSL_version(ssl_.get()) == DTLS1_3_VERSION) {
        track_records_ = true;
        write_epoch_ = 3;
      }
      count_records_ = true;
      SetUsageLimits();
      state_->handshaking = 0;
      state_->open = 1;
      DTLS_STAT_RECORD_TIMESTAMP(DTLSSessionStats, handshake_completed_at);

      // Skip only the emit on failure: the read below and the cycle_depth_
      // decrement at the end of Cycle() still have to happen.
      Local<Value> str;
      if (ToV8Value(env()->context(), SSL_get_version(ssl_.get()))
              .ToLocal(&str)) {
        Local<Value> argv[] = {str};
        EmitCallback(DTLS_CB_SESSION_HANDSHAKE, 1, argv);
      }
    }
  }

  // Read any decrypted application data.
  ClearOut();
  // Then anything that has to follow from what was read: a KeyUpdate the
  // peer asked for, and application data held while a KeyUpdate of ours
  // awaited the ACK that has now arrived.
  RecoverDroppedKeyUpdate();
  if (destroyed_) return;
  AnswerKeyUpdateRequest();
  ConfirmPeerKeyUpdate();
  StartDeferredKeyUpdate();
  if (!FlushDeferredSends()) return;
  // Flush any pending encrypted output.
  EncOut();
  if (!CheckUsageLimits()) return;

  UpdateTimer();
}

void DTLSSession::ClearOut() {
  if (destroyed_) return;

  // Try to read decrypted application data from OpenSSL. A DTLS record's
  // plaintext is at most 2^14 bytes, so one SSL_read yields at most that much.
  uint8_t buf[16384];
  int read;

  while ((read = SSL_read(ssl_.get(), buf, sizeof(buf))) > 0) {
    DTLS_STAT_INCREMENT_N(DTLSSessionStats, bytes_received, read);
    DTLS_STAT_INCREMENT(DTLSSessionStats, messages_received);
    // DTLS 1.2 reports no decrypted record as such; see SSLMsgCallback().
    // DTLS reads one record per SSL_read().
    if (count_records_ && SSL_version(ssl_.get()) != DTLS1_3_VERSION) {
      records_authenticated_++;
    }

    // Only materialise the payload as a JS Buffer if something is listening.
    // JS sets this flag from the onmessage setter; without the check, every
    // datagram was copied into the heap and dispatched into JS only for the
    // handler to find no listener and drop it. Reading continues either way,
    // so the data is still drained out of OpenSSL rather than accumulating.
    if (!state_->has_message_listener) continue;

    // continue, not return: this loop is what drains OpenSSL, and bailing
    // out of it would leave the remaining records buffered.
    Local<Object> chunk;
    if (!Buffer::Copy(env(), reinterpret_cast<const char*>(buf), read)
             .ToLocal(&chunk)) {
      continue;
    }
    Local<Value> argv[] = {chunk};
    EmitCallback(DTLS_CB_SESSION_MESSAGE, 1, argv);
    // The message handler may have destroyed the session synchronously; stop
    // reading if so (Cycle()'s strong reference keeps `this` itself alive).
    if (destroyed_) return;
  }

  int err = SSL_get_error(ssl_.get(), read);
  switch (err) {
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE:
      // Normal - need more data or need to flush.
      break;

    case SSL_ERROR_ZERO_RETURN:
      // Peer sent close_notify.
      if (!closed_) {
        closed_ = true;
        state_->closing = 1;
        state_->open = 0;
        // Send our close_notify back.
        SSL_shutdown(ssl_.get());
        EncOut();
        // Detach from the endpoint's session table before notifying JS so an
        // observer of the close sees a consistent session count. Cycle() holds
        // a strong reference for the duration of the pump.
        if (auto ep = endpoint_.get()) ep->RemoveSession(remote_address_);
        Local<Value> argv[] = {};
        EmitCallback(DTLS_CB_SESSION_CLOSE, 0, argv);
        Destroy();
      }
      break;

    case SSL_ERROR_SSL: {
      // SSL error during handshake or data exchange.
      std::string message = FormatSSLError(err);
      DiscardReportedErrors();
      // Flush any fatal alert OpenSSL queued for the peer before emitting the
      // error, which tears the session down and detaches the endpoint.
      EncOut();
      Local<Value> str;
      if (ToV8Value(env()->context(), message).ToLocal(&str)) {
        Local<Value> argv[] = {str};
        EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
      }
      break;
    }

    default:
      break;
  }
}

void DTLSSession::EncOut() {
  if (destroyed_) return;
  auto ep = endpoint_.get();
  if (ep == nullptr) return;

  // enc_out_ is a datagram BIO, so each BIO_read yields exactly one datagram
  // -- one DTLS record as OpenSSL framed it against the MTU. Loop because a
  // single flight is several records, and send each one separately rather than
  // concatenating them into a datagram that would need IP fragmentation.
  //
  // BIO_pending() on a datagram BIO reports the size of the next datagram, so
  // the buffer can be sized to it exactly. Reading into a smaller one would
  // silently truncate the record, and a fixed 64 KiB frame is a lot of stack
  // for a ~1200 byte datagram in a function Cycle() can re-enter.
  MaybeStackBuffer<uint8_t, 1500> buf;
  for (;;) {
    size_t pending = BIO_pending(enc_out_);
    if (pending == 0) break;
    buf.AllocateSufficientStorage(pending);
    int read = BIO_read(enc_out_, buf.out(), pending);
    if (read <= 0) break;
    SendDatagram(buf.out(), read);
    // A record that cannot be sent will not be retransmitted into
    // existence: EMSGSIZE means the MTU is wrong for this path and
    // ENETUNREACH means there is no path. Both used to present as a
    // handshake that went quiet until the timeout. Keep the first, since
    // the rest of the flight will fail the same way.
    if (send_error_ != 0 || destroyed_) break;
  }
}

namespace {
// The length of the DTLS 1.3 record starting at |data|, header included, and
// of its header, or false if it is not a whole unified-header record. OpenSSL
// always sets the length bit when it writes one.
bool SplitRecord(const uint8_t* data,
                 size_t len,
                 size_t* header_len,
                 size_t* record_len) {
  if (len == 0 || (data[0] & 0xe0) != 0x20 || (data[0] & 0x10) != 0 ||
      (data[0] & 0x04) == 0) {
    return false;
  }
  size_t hlen = 1 + ((data[0] & 0x08) ? 2 : 1) + 2;
  if (len < hlen) return false;
  size_t body = (static_cast<size_t>(data[hlen - 2]) << 8) | data[hlen - 1];
  if (len - hlen < body) return false;
  *header_len = hlen;
  *record_len = hlen + body;
  return true;
}
}  // namespace

void DTLSSession::SendDatagram(const uint8_t* data, size_t len) {
  auto ep = endpoint_.get();
  if (ep == nullptr) return;

  // Match each record against the queue SSLMsgCallback() filled. Anything
  // that does not match -- which would mean a record written without being
  // reported -- empties the queue rather than misattributing what follows.
  bool own_key_update = false;
  uint64_t key_update_epoch = 0;
  bool has_anchor = false;
  if (track_records_) {
    size_t off = 0;
    while (off < len) {
      size_t hlen, rlen;
      if (!SplitRecord(data + off, len - off, &hlen, &rlen) ||
          out_records_.empty() || out_records_.front().header_len != hlen ||
          memcmp(out_records_.front().header, data + off, hlen) != 0) {
        out_records_.clear();
        break;
      }
      const OutRecord rec = out_records_.front();
      out_records_.pop_front();
      if (rec.kind == OutRecord::Kind::kAck && capture_anchor_) {
        capture_anchor_ = false;
        anchor_.assign(data + off, data + off + rlen);
        anchor_epoch_ = rec.epoch;
      } else if (rec.kind == OutRecord::Kind::kKeyUpdate) {
        own_key_update = true;
        key_update_epoch = rec.epoch;
      }
      if (!anchor_.empty() && rlen == anchor_.size() &&
          memcmp(data + off, anchor_.data(), rlen) == 0) {
        has_anchor = true;
      }
      off += rlen;
    }
  }

  // The current KeyUpdate (first sent or retransmitted) goes behind its
  // anchors; see anchor_ and anchor_datagrams_.
  bool current = own_key_update && key_update_epoch == key_update_epoch_;
  if (current) {
    for (const auto& datagram : anchor_datagrams_) {
      int err = ep->SendTo(remote_address_, datagram.data(), datagram.size());
      if (err != 0 && send_error_ == 0) send_error_ = err;
    }
  }
  std::vector<uint8_t> datagram;
  if (own_key_update && !has_anchor && !anchor_.empty() &&
      anchor_epoch_ == key_update_epoch &&
      anchor_.size() + len <= static_cast<size_t>(ep->mtu())) {
    datagram = anchor_;
  }
  datagram.insert(datagram.end(), data, data + len);
  int err = ep->SendTo(remote_address_, datagram.data(), datagram.size());
  if (err != 0 && send_error_ == 0) send_error_ = err;
  if (current) {
    key_update_datagrams_ = anchor_datagrams_;
    key_update_datagrams_.push_back(std::move(datagram));
  }
}

bool DTLSSession::HandshakeDeadlineExpired() const {
  if (handshake_deadline_ == 0 || handshake_complete_) return false;
  return uv_hrtime() / 1000000 >= handshake_deadline_;
}

long DTLSSession::PeerVerifyResult() const {  // NOLINT(runtime/int)
  // SSL_get_verify_result() reports X509_V_OK when the peer sent no
  // certificate at all, because there was nothing to find fault with. Route
  // through ncrypto, which reports std::nullopt for that case (allowing for
  // PSK, where the identity was authenticated by the key instead) so it can
  // be distinguished from a certificate that actually verified.
  return ssl_.verifyPeerCertificate().value_or(
      X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
}

bool DTLSSession::PeerVerificationPassed() {
  // Consulted on every completed handshake rather than only a resumed one. It
  // costs nothing where OpenSSL already enforced -- there the handshake
  // failed and never reached here -- and it also covers a resumption the
  // server refused, where the result restored by SSL_set_session() stays on
  // the connection unless the full handshake that replaced it verified
  // something of its own.
  //
  // Whether a failure is fatal is decided by the verify mode OpenSSL itself
  // was given, read back off the SSL rather than tracked beside it, so the
  // two cannot disagree -- including after an SNI callback swapped the
  // SSL_CTX out from under this connection.
  //
  // A client aborts on a bad chain whenever the mode is not SSL_VERIFY_NONE.
  // That is the test OpenSSL itself applies when processing the server's
  // certificate -- it validates "if any flag is set", not only for
  // SSL_VERIFY_PEER -- and it is the whole of what rejectUnauthorized selects
  // between.
  //
  // A server sets SSL_VERIFY_PEER for requestCert and adds
  // SSL_VERIFY_FAIL_IF_NO_PEER_CERT only when rejectUnauthorized is set too:
  // requestCert on its own installs a permissive verify callback precisely so
  // the application can judge the certificate itself, so it is the added flag
  // and not SSL_VERIFY_PEER that marks a failure fatal there.
  int mode = SSL_get_verify_mode(ssl_.get());
  bool fatal = is_server_ ? (mode & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) != 0
                          : mode != SSL_VERIFY_NONE;
  if (!fatal) return true;

  // Exactly the result session.authorized reports, so what is refused here
  // and what reads as unauthorized there cannot drift apart. It is also the
  // predicate node:tls applies -- TLSWrap::VerifyError() is the same
  // verifyPeerCertificate().value_or() -- so a peer authenticated by a PSK
  // rather than a certificate passes on the strength of the cipher's auth
  // method, as it does there.
  //
  // One difference from node:tls, which additionally requires a peer
  // certificate because ncrypto reports X509_V_OK for a TLS 1.3 resumption
  // without one: a DTLS 1.2 resumption restores the peer certificate along
  // with the result, so there is a real result to read here. Enabling DTLS
  // 1.3, once the bundled OpenSSL offers it, means revisiting this.
  long verify_error = PeerVerifyResult();  // NOLINT(runtime/int)
  if (verify_error == X509_V_OK) return true;

  // enc_out_ is deliberately not flushed, unlike the alert path in
  // CycleInner(): there is no alert queued to get out, and what is queued is
  // this side's own Finished. The peer is left to time out, as it is for
  // every other handshake failure that OpenSSL did not itself alert on.
  std::string message = "Peer certificate verification failed: ";
  message += ncrypto::X509Pointer::ErrorCode(verify_error);
  Local<Value> str;
  if (ToV8Value(env()->context(), message).ToLocal(&str)) {
    Local<Value> argv[] = {str};
    EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
  }
  return false;
}

void DTLSSession::AwaitAddressValidation() {
  address_validated_ = false;
  announced_ = false;
  validation_deadline_ = uv_hrtime() / 1000000 + kValidationTimeoutMs;
}

bool DTLSSession::ValidationDeadlineExpired() const {
  return validation_deadline_ != 0 &&
         uv_hrtime() / 1000000 >= validation_deadline_;
}

void DTLSSession::Announce() {
  announced_ = true;
  validation_deadline_ = 0;
  auto ep = endpoint_.get();
  if (ep == nullptr) {
    Destroy();
    return;
  }
  ep->AnnounceSession(this);
  // The new-session handler may have destroyed the session.
  if (destroyed_) return;
  FlushEarlyKeylog();
}

void DTLSSession::FlushEarlyKeylog() {
  if (early_keylog_.empty()) return;
  // Swapped out first: the handler may destroy the session, which discards
  // whatever is still held.
  std::vector<std::string> lines;
  lines.swap(early_keylog_);
  if (state_->has_keylog_listener) {
    HandleScope handle_scope(env()->isolate());
    Context::Scope context_scope(env()->context());
    for (const std::string& line : lines) {
      if (destroyed_) break;
      Local<Value> str;
      if (!ToV8Value(env()->context(), line).ToLocal(&str)) continue;
      Local<Value> argv[] = {str};
      EmitCallback(DTLS_CB_SESSION_KEYLOG, 1, argv);
    }
  }
  for (std::string& line : lines) OPENSSL_cleanse(line.data(), line.size());
}

void DTLSSession::DiscardEarlyKeylog() {
  for (std::string& line : early_keylog_) {
    OPENSSL_cleanse(line.data(), line.size());
  }
  early_keylog_.clear();
}

void DTLSSession::EmitHandshakeTimeout() {
  if (!announced_) {
    Destroy();
    return;
  }
  HandleScope hs(env()->isolate());
  Context::Scope cs(env()->context());
  Local<Value> message;
  // After the handshake the only thing retransmitted is a post-handshake
  // message -- a KeyUpdate or NewSessionTicket -- that the peer never
  // acknowledged, and calling that a handshake timeout would mislead.
  if (!ToV8Value(env()->context(),
                 handshake_complete_ ? "DTLS retransmission timeout"
                                     : "DTLS handshake timeout")
           .ToLocal(&message)) {
    return;
  }
  Local<Value> argv[] = {message};
  EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
}

void DTLSSession::UpdateTimer() {
  if (destroyed_) return;

  struct timeval tv;
  bool have_timeout = DTLSv1_get_timeout(ssl_.get(), &tv);

  // An unannounced session has to wake at its validation deadline whether or
  // not OpenSSL wants to retransmit anything: a peer that sent the one
  // ClientHello and went quiet would otherwise hold the slot until the
  // handshake deadline.
  if (!announced_ && validation_deadline_ != 0) {
    uint64_t now = uv_hrtime() / 1000000;
    uint64_t remaining =
        validation_deadline_ > now ? validation_deadline_ - now : 1;
    if (have_timeout) {
      uint64_t timeout_ms = tv.tv_sec * 1000 + tv.tv_usec / 1000;
      if (timeout_ms < remaining) remaining = timeout_ms == 0 ? 1 : timeout_ms;
    }
    retransmit_timer_.Update(remaining);
    return;
  }

  // A dropped KeyUpdate being resent wakes the same timer.
  if (resend_deadline_ != 0) {
    uint64_t now = uv_hrtime() / 1000000;
    uint64_t remaining = resend_deadline_ > now ? resend_deadline_ - now : 1;
    if (!have_timeout) {
      retransmit_timer_.Update(remaining);
      return;
    }
    uint64_t timeout_ms = tv.tv_sec * 1000 + tv.tv_usec / 1000;
    retransmit_timer_.Update(
        std::max<uint64_t>(1, std::min<uint64_t>(timeout_ms, remaining)));
    return;
  }

  if (have_timeout) {
    uint64_t timeout_ms = tv.tv_sec * 1000 + tv.tv_usec / 1000;
    if (timeout_ms == 0) timeout_ms = 1;  // Minimum 1ms.

    // Wake at the deadline if it falls first. The retransmit schedule doubles
    // -- 1s, 3s, 7s, 15s, 31s -- so without this a 60s limit would not be
    // noticed until 63s, and a shorter one could be out by almost its own
    // length.
    if (handshake_deadline_ > 0 && !handshake_complete_) {
      uint64_t now = uv_hrtime() / 1000000;
      uint64_t remaining =
          handshake_deadline_ > now ? handshake_deadline_ - now : 1;
      if (remaining < timeout_ms) timeout_ms = remaining;
    }

    retransmit_timer_.Update(timeout_ms);
  } else {
    // No timeout needed (handshake complete or not started).
    retransmit_timer_.Stop();
  }
}

// Returns the number of bytes written, or -1 with a JS exception pending.
// Every failure path throws: a bare -1 return is trivially ignored, and
// send() already throws for a destroyed session and for a bad argument type,
// so returning a sentinel from the remaining paths was the inconsistency.
int DTLSSession::Send(const uint8_t* data, size_t len) {
  // Kept as a guard, not as a message anyone reads. JavaScript drops the
  // handle on close and on destroy, and its own send() refuses a null one
  // first, so this cannot be reached through the public API -- including
  // when the peer closes, where the close callback clears the handle before
  // control returns. Instrumented across the suite and a close/send race:
  // never taken. Do not align the wording with the JavaScript message on the
  // assumption that a caller can see both.
  if (destroyed_ || closed_) {
    THROW_ERR_INVALID_STATE(env(), "Session is closed");
    return -1;
  }

  if (!handshake_complete_) {
    THROW_ERR_INVALID_STATE(
        env(), "Cannot send application data before the handshake completes");
    return -1;
  }

  // DTLS carries application data in a single record per datagram and does
  // not fragment it, so anything above the maximum plaintext record length is
  // unsendable. Report the limit rather than letting SSL_write fail opaquely.
  //
  // One byte less under DTLS 1.3. RFC 8446 section 5.4 allows the full 2^14
  // of content, so a TLSInnerPlaintext of up to 2^14 + 1 bytes with its
  // content type byte. OpenSSL 4.1's dtls_process_record()
  // (deps/openssl/openssl/ssl/record/methods/dtls_meth.c) compares the
  // decrypted record with rl->max_frag_len -- 2^14 -- while it still ends in
  // the content type byte and any padding; tls13_post_process_record()
  // (ssl/record/methods/tls13_meth.c), which strips them and applies the
  // correct check, only runs after it. A record carrying 2^14 bytes of data
  // therefore arrives one byte over, and the receiver ends the association
  // with record_overflow. Every OpenSSL-based peer -- including another
  // Node.js -- is affected, so staying under it is not optional. Nothing
  // raises rl->max_frag_len above 2^14 to compensate: the
  // max_fragment_length extension, its only other source, can only lower it.
  const size_t max_len = SSL_version(ssl_.get()) == DTLS1_3_VERSION
                             ? SSL3_RT_MAX_PLAIN_LENGTH - 1
                             : SSL3_RT_MAX_PLAIN_LENGTH;
  if (len > max_len) {
    THROW_ERR_OUT_OF_RANGE(
        env(),
        "data is %zu bytes, which exceeds the %zu byte maximum for a single "
        "DTLS record",
        len,
        max_len);
    return -1;
  }

  MarkPopErrorOnReturn mark_pop_error_on_return;

  // Anything sent while earlier data is still held goes behind it, so the
  // peer receives what is sent in the order it was sent. Data is held too
  // while a KeyUpdate OpenSSL dropped is being recovered, as OpenSSL itself
  // would have held it until the ACK.
  if (!deferred_sends_.empty() || key_update_dropped_) {
    return DeferSend(data, len) ? static_cast<int>(len) : -1;
  }

  // Normally the session has failed by the time a limit is reached, but a
  // send() from inside a callback that Cycle() is running gets here before
  // Cycle() has checked; the check that follows it fails the session.
  if (UsageLimit limit = ReachedUsageLimit(); limit != UsageLimit::kNone) {
    env()->isolate()->ThrowException(UsageLimitException(limit));
    return -1;
  }

  int written = SSL_write(ssl_.get(), data, len);
  if (written <= 0) {
    int err = SSL_get_error(ssl_.get(), written);
    // OpenSSL installs its new sending keys as soon as it has written a
    // KeyUpdate, and RFC 9147 section 8 forbids using them before the
    // KeyUpdate is acknowledged, so until the ACK arrives SSL_write() enters
    // the state machine, finds it waiting, and reports a want-read. That is
    // a round trip, or a retransmission timeout if the KeyUpdate or its ACK
    // is lost, and it happens to a session that did not ask for it too: one
    // that answers a peer's update_requested waits in the same way. The data
    // is held and written once the ACK has been processed rather than
    // refused, which would make every send() fallible for as long as a
    // KeyUpdate is in flight.
    //
    // The SSL_write() that hits this may itself have written a KeyUpdate
    // owed to the peer, so flush and arm the retransmission timer first.
    if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
        SSL_version(ssl_.get()) == DTLS1_3_VERSION &&
        !SSL_is_init_finished(ssl_.get())) {
      EncOut();
      UpdateTimer();
      return DeferSend(data, len) ? static_cast<int>(len) : -1;
    }
    std::string message = FormatSSLError(err);
    THROW_ERR_CRYPTO_OPERATION_FAILED(env(), message.c_str());
    return -1;
  }

  DTLS_STAT_INCREMENT_N(DTLSSessionStats, bytes_sent, written);
  DTLS_STAT_INCREMENT(DTLSSessionStats, messages_sent);
  EncOut();
  // Start the automatic key update, or fail the session, now rather than
  // with the next datagram; see CheckUsageLimits(). Cycle() may tear the
  // session down, but the record was written within the limit.
  if (UsageLimitDue()) Cycle();
  return written;
}

bool DTLSSession::DeferSend(const uint8_t* data, size_t len) {
  if (deferred_send_bytes_ + len > kMaxDeferredSendBytes) {
    THROW_ERR_INVALID_STATE(env(),
                            "Cannot hold more than %zu bytes of application "
                            "data while a key update is awaiting "
                            "acknowledgement",
                            kMaxDeferredSendBytes);
    return false;
  }
  deferred_sends_.emplace_back(data, data + len);
  deferred_send_bytes_ += len;
  return true;
}

bool DTLSSession::FlushDeferredSends() {
  if (key_update_dropped_) return !destroyed_;
  while (!deferred_sends_.empty() && !destroyed_) {
    // A held burst could take the session past a usage limit. Stop at the
    // point CheckUsageLimits() acts on, so that a DTLS 1.3 client updates
    // its keys before writing the rest, and anything else fails at the
    // limit rather than past it.
    if (UsageLimitDue()) return true;
    const std::vector<uint8_t>& data = deferred_sends_.front();
    int written = SSL_write(ssl_.get(), data.data(), data.size());
    if (written <= 0) {
      int err = SSL_get_error(ssl_.get(), written);
      // Still waiting -- or waiting again, for a KeyUpdate answering one the
      // peer sent meanwhile. Keep the rest for the next pass.
      if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        return true;
      }
      std::string message = FormatSSLError(err);
      EncOut();
      Local<Value> str;
      if (ToV8Value(env()->context(), message).ToLocal(&str)) {
        Local<Value> argv[] = {str};
        EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
      }
      return false;
    }
    DTLS_STAT_INCREMENT_N(DTLSSessionStats, bytes_sent, written);
    DTLS_STAT_INCREMENT(DTLSSessionStats, messages_sent);
    deferred_send_bytes_ -= data.size();
    deferred_sends_.pop_front();
  }
  return !destroyed_;
}

void DTLSSession::AnswerKeyUpdateRequest() {
  // A peer's update_requested leaves SSL_get_key_update_type() set to the
  // update_not_requested KeyUpdate owed in reply, and since OpenSSL 4.1.1
  // (openssl/openssl#32934), which DTLS 1.3 requires, puts the connection
  // back into init. OpenSSL then leaves the reply for the next SSL_write()
  // or SSL_do_handshake(), as RFC 8446 section 4.6.3 permits ("prior to
  // sending its next Application Data record"). A session that only
  // receives would never send it, so the peer's receiving keys would never
  // change, and one that does send would have that send held for the round
  // trip. Drive the state machine now instead: it writes the reply and then
  // waits for its acknowledgement. SSL_key_update() covers a connection that
  // is not in init, which it puts back into init for the SSL_read() in
  // ClearOut() to write the reply.
  if (!handshake_complete_ || destroyed_ ||
      SSL_get_key_update_type(ssl_.get()) == SSL_KEY_UPDATE_NONE) {
    return;
  }
  if (!SSL_is_init_finished(ssl_.get())) {
    MarkPopErrorOnReturn mark_pop_error_on_return;
    SSL_do_handshake(ssl_.get());
    return;
  }
  if (SSL_key_update(ssl_.get(), SSL_get_key_update_type(ssl_.get())) == 1) {
    ClearOut();
  }
}

void DTLSSession::RecoverDroppedKeyUpdate() {
  // Only a client has KeyUpdates of its own to lose, and only it may send
  // one to recover; see UpdateKey().
  if (!key_update_dropped_ || is_server_ || resend_deadline_ != 0 ||
      key_update_datagrams_.empty() || !SSL_is_init_finished(ssl_.get())) {
    return;
  }

  // Reading the message that set key_update_dropped_ is only presumed to
  // have emptied the retransmission queue. OpenSSL stops its retransmission
  // timer in the same step (dtls1_stop_timer()), and nothing else this
  // client had in flight could keep it running, so a timer still running
  // means OpenSSL is retransmitting the KeyUpdate itself -- an OpenSSL in
  // which openssl/openssl#32878 is fixed -- and there is nothing to recover.
  struct timeval timeout;
  if (DTLSv1_get_timeout(ssl_.get(), &timeout) == 1) {
    key_update_dropped_ = false;
    return;
  }

  if (awaiting_peer_key_update_) {
    // The KeyUpdate asked for the server's. If the server has it, it is
    // answering, and until the client acknowledges the answer another
    // KeyUpdate from the client would end the session (see UpdateKey()).
    // So send the same datagram again, as OpenSSL would have resent the
    // KeyUpdate, until the answer arrives -- the server retransmits that
    // until it is acknowledged, so it does arrive once the server has the
    // KeyUpdate. A copy the server already has is discarded as a replay.
    resend_interval_ = 1000;
    resend_count_ = 0;
    ResendKeyUpdate();
    return;
  }

  // The KeyUpdate did not ask for the server's, so the server is not
  // waiting on anything and another KeyUpdate is safe. Send one, carrying
  // the datagram that held the dropped one ahead of it (anchor_): the server
  // reads the dropped KeyUpdate first, or discards it as a replay if it has
  // it already, and OpenSSL retransmits the new one, and waits for its ACK,
  // as usual. That ACK shows the server has both.
  //
  // Each dropped KeyUpdate stays in the chain, so a server that is still
  // missing the first one reads them all in order. A server sends a client
  // only so many NewSessionTickets, so the chain stays short; past
  // kMaxAnchorDatagrams it is refused and the session fails, which is what
  // would happen anyway if the oldest were left out and the server lacked it.
  constexpr size_t kMaxAnchorDatagrams = 16;
  if (key_update_datagrams_.size() > kMaxAnchorDatagrams) {
    EmitHandshakeTimeout();
    return;
  }
  anchor_datagrams_ = key_update_datagrams_;
  key_update_dropped_ = false;
  recovering_ = true;
  if (SSL_key_update(ssl_.get(), SSL_KEY_UPDATE_NOT_REQUESTED) == 1) {
    ClearOut();
  }
  recovering_ = false;
}

bool DTLSSession::ResendKeyUpdate() {
  auto ep = endpoint_.get();
  if (ep == nullptr || destroyed_) return false;
  // As many times as OpenSSL would have retransmitted it before giving up
  // (DTLS1_TMO_ALERT_COUNT), and then the session fails as it would have.
  if (resend_count_++ >= DTLS1_TMO_ALERT_COUNT) {
    resend_deadline_ = 0;
    EmitHandshakeTimeout();
    return false;
  }
  DTLS_STAT_INCREMENT(DTLSSessionStats, retransmit_count);
  for (const auto& datagram : key_update_datagrams_) {
    int err = ep->SendTo(remote_address_, datagram.data(), datagram.size());
    if (err != 0 && send_error_ == 0) send_error_ = err;
  }
  resend_deadline_ = uv_hrtime() / 1000000 + resend_interval_;
  resend_interval_ = std::min<uint64_t>(resend_interval_ * 2, 60000);
  return true;
}

void DTLSSession::StartDeferredKeyUpdate() {
  if (deferred_key_update_ == SSL_KEY_UPDATE_NONE || destroyed_ ||
      !SSL_is_init_finished(ssl_.get()) || awaiting_peer_key_update_ ||
      confirm_due_ || key_update_dropped_ ||
      SSL_get_key_update_type(ssl_.get()) != SSL_KEY_UPDATE_NONE) {
    return;
  }
  int type = deferred_key_update_;
  deferred_key_update_ = SSL_KEY_UPDATE_NONE;
  // As in UpdateKey(): SSL_read() writes the KeyUpdate.
  if (SSL_key_update(ssl_.get(), type) == 1) ClearOut();
}

void DTLSSession::ConfirmPeerKeyUpdate() {
  // The server answers an update_requested KeyUpdate with one of its own and
  // then waits for the ACK; until that arrives, a KeyUpdate from the client
  // ends the session (see UpdateKey()). The client's ACK can be lost, and
  // nothing the server sends afterwards shows the client that it got
  // through: the server writes no application data while it waits, and
  // there is nothing else to send. So the client sends one more KeyUpdate,
  // without update_requested, behind the ACK in the same datagram (anchor_).
  // The server processes the ACK first and is out of that state by the time
  // it reads the KeyUpdate, and the ACK it returns for that KeyUpdate shows
  // the client that the server is done. The update the application asked
  // for is complete once it has been acknowledged, and the next one starts
  // from a server that can take it.
  //
  // Not when the client is already answering the server's own request: the
  // answer goes out behind the ACK the same way and serves the same
  // purpose.
  if (!confirm_due_ || destroyed_ || !SSL_is_init_finished(ssl_.get())) {
    return;
  }
  confirm_due_ = false;
  if (SSL_get_key_update_type(ssl_.get()) != SSL_KEY_UPDATE_NONE) return;
  if (SSL_key_update(ssl_.get(), SSL_KEY_UPDATE_NOT_REQUESTED) == 1) {
    ClearOut();
  }
}

namespace {
// Replacements for the AEAD usage limits, set by SetAeadLimitsForTesting();
// 0 for the negotiated cipher's own.
std::atomic<uint64_t> test_confidentiality_limit{0};
std::atomic<uint64_t> test_integrity_limit{0};

// The point at which a DTLS 1.3 client starts an automatic key update: half
// of a limit. A key update takes a round trip, or a few retransmissions on
// a lossy path, and the other half leaves room for many of them however
// fast records are sent.
uint64_t AutomaticUpdatePoint(uint64_t limit) {
  return limit / 2 > 0 ? limit / 2 : 1;
}
}  // namespace

void DTLSSession::SetAeadLimitsForTesting(
    const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsNumber());
  CHECK(args[1]->IsNumber());
  test_confidentiality_limit =
      static_cast<uint64_t>(args[0].As<Number>()->Value());
  test_integrity_limit = static_cast<uint64_t>(args[1].As<Number>()->Value());
}

void DTLSSession::SetUsageLimits() {
  // RFC 8446 section 5.5 and RFC 9147 section 4.5.3 give the limits for the
  // DTLS 1.3 suites, and RFC 9147 appendix B those for AES-CCM. They are
  // properties of the AEAD rather than of the protocol version, so they
  // apply to the DTLS 1.2 suites built on the same AEADs, except that
  // RFC 9325 section 4.4 gives AES-GCM under DTLS 1.2, with its partly
  // explicit nonce, an integrity limit of 2^28. A suite that is not an AEAD
  // -- a DTLS 1.2 CBC suite -- has neither.
  //
  // AES-CCM-8's 64-bit tag allows only 2^7 forgery attempts for the same
  // margin (RFC 9147 appendix B.3), and RFC 9147 forbids it in DTLS without
  // further safeguards against forgery. It is only negotiated when
  // configured explicitly -- under DTLS 1.2, which cannot update its keys,
  // so anyone able to send that many forged records could end the session.
  // It gets that limit unless the ccm8IntegrityLimit option raises it, at
  // most to AES-CCM's own.
  confidentiality_limit_ = 0;
  integrity_limit_ = 0;
  const SSL_CIPHER* cipher = SSL_get_current_cipher(ssl_.get());
  if (cipher != nullptr && SSL_CIPHER_is_aead(cipher)) {
    const bool dtls13 = SSL_version(ssl_.get()) == DTLS1_3_VERSION;
    const char* name = SSL_CIPHER_get_name(cipher);
    const bool short_tag =
        name != nullptr &&
        (strstr(name, "CCM8") != nullptr || strstr(name, "CCM_8") != nullptr);
    switch (SSL_CIPHER_get_cipher_nid(cipher)) {
      case NID_aes_128_gcm:
      case NID_aes_256_gcm:
        confidentiality_limit_ = 23726566;  // 2^24.5
        integrity_limit_ = dtls13 ? uint64_t{1} << 36 : uint64_t{1} << 28;
        break;
      case NID_chacha20_poly1305:
        integrity_limit_ = uint64_t{1} << 36;
        break;
      case NID_aes_128_ccm:
      case NID_aes_256_ccm:
        confidentiality_limit_ = uint64_t{1} << 23;
        integrity_limit_ =
            short_tag ? ccm8_integrity_limit_ : uint64_t{11863283};  // 2^23.5
        break;
      default:
        break;
    }
  }
  if (uint64_t limit = test_confidentiality_limit; limit != 0) {
    confidentiality_limit_ = limit;
  }
  if (uint64_t limit = test_integrity_limit; limit != 0) {
    integrity_limit_ = limit;
  }
}

uint64_t DTLSSession::CurrentRejections() const {
  return records_seen_ > records_authenticated_
             ? records_seen_ - records_authenticated_
             : 0;
}

uint64_t DTLSSession::ConfidentialityCutoff() const {
  return confidentiality_limit_ > 1 ? confidentiality_limit_ - 1
                                    : confidentiality_limit_;
}

DTLSSession::UsageLimit DTLSSession::ReachedUsageLimit() const {
  if (!count_records_) return UsageLimit::kNone;
  if (integrity_limit_ != 0 && CurrentRejections() >= integrity_limit_) {
    return UsageLimit::kIntegrity;
  }
  if (confidentiality_limit_ != 0 &&
      records_protected_ >= ConfidentialityCutoff()) {
    return UsageLimit::kConfidentiality;
  }
  return UsageLimit::kNone;
}

std::string DTLSSession::UsageLimitMessage(UsageLimit limit) const {
  const SSL_CIPHER* cipher = SSL_get_current_cipher(ssl_.get());
  const char* name = cipher != nullptr ? SSL_CIPHER_get_name(cipher) : "?";
  if (limit == UsageLimit::kIntegrity) {
    return "DTLS session closed: " + std::to_string(CurrentRejections()) +
           " records failed authentication under one key, the AEAD "
           "integrity limit for " +
           name;
  }
  std::string reason;
  if (SSL_version(ssl_.get()) != DTLS1_3_VERSION) {
    reason = "; DTLS 1.2 cannot update its keys";
  } else if (is_server_) {
    reason = "; the client did not update the keys in time";
  } else {
    reason = "; a key update did not complete in time";
  }
  return "DTLS session closed: the AEAD confidentiality limit for " +
         std::string(name) + " allows " +
         std::to_string(confidentiality_limit_) + " records under one key" +
         reason;
}

Local<Object> DTLSSession::UsageLimitException(UsageLimit limit) const {
  std::string message = UsageLimitMessage(limit);
  return limit == UsageLimit::kIntegrity
             ? ERR_DTLS_INTEGRITY_LIMIT(env()->isolate(), message)
             : ERR_DTLS_CONFIDENTIALITY_LIMIT(env()->isolate(), message);
}

bool DTLSSession::UsageLimitDue() const {
  if (!count_records_ || destroyed_) return false;
  uint64_t integrity = integrity_limit_;
  uint64_t confidentiality = ConfidentialityCutoff();
  if (SSL_version(ssl_.get()) == DTLS1_3_VERSION) {
    // A server's only automatic update is for the integrity limit on what
    // it receives, which only it can see. The client updates the server's
    // sending keys as well as its own, having counted what it received
    // under them; were the server to update for the confidentiality limit
    // too, the two would start at the same time, and KeyUpdates that cross
    // are more than a server can get past (see UpdateKey()). A server whose
    // client has not updated in time fails at that limit, as before.
    if (integrity != 0) integrity = AutomaticUpdatePoint(integrity);
    if (confidentiality != 0 && !is_server_) {
      confidentiality = AutomaticUpdatePoint(confidentiality_limit_);
      if (records_authenticated_ >= confidentiality) return true;
    }
  }
  return (integrity != 0 && CurrentRejections() >= integrity) ||
         (confidentiality != 0 && records_protected_ >= confidentiality);
}

bool DTLSSession::CheckUsageLimits() {
  if (destroyed_) return false;
  if (!count_records_) return true;
  stats_.Data()->records_rejected = rejected_before_ + CurrentRejections();

  // RFC 9147 section 4.5.3: a session SHOULD NOT protect more records with
  // one key than the confidentiality limit allows, and SHOULD close the
  // connection once more records have failed authentication under one key
  // than the integrity limit allows. A DTLS 1.3 client updates the keys long
  // before either, and a server before the integrity limit, below; this is
  // for a DTLS 1.2 session, which has no way to, for a DTLS 1.3 server whose
  // client has not updated the keys in time, and for an update that has not
  // completed in time. Either way the peer is told with a close_notify:
  // the confidentiality limit counts as reached one record short of it, so
  // the close_notify is the last record it allows.
  if (UsageLimit limit = ReachedUsageLimit(); limit != UsageLimit::kNone) {
    closed_ = true;
    SSL_shutdown(ssl_.get());
    EncOut();
    HandleScope handle_scope(env()->isolate());
    Local<Value> argv[] = {UsageLimitException(limit)};
    EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
    // JavaScript tears the session down on an error. Nothing more may be
    // protected with these keys if it did not.
    Destroy();
    return false;
  }

  // A DTLS 1.3 client nearing a limit updates the keys in both directions:
  // its own sending keys for the confidentiality limit on what it sends,
  // and, with update_requested, the server's, which are the client's
  // receiving keys and so carry both the confidentiality limit on what the
  // server sends and the integrity limit on what the client receives. RFC
  // 9147 section 4.5.3 asks for update_requested before the integrity limit
  // for this reason. A server does the same nearing the integrity limit on
  // what it receives, the client's sending keys, which only the server can
  // see being attacked; see UsageLimitDue(). The update waits for one
  // already in progress, and for OpenSSL to be done with anything else it
  // waits on, such as the ACK of a server's session tickets; it completes
  // like one from UpdateKey(), a client's extra KeyUpdate of
  // ConfirmPeerKeyUpdate() included.
  if (SSL_version(ssl_.get()) == DTLS1_3_VERSION && UsageLimitDue() &&
      SSL_is_init_finished(ssl_.get()) && !awaiting_peer_key_update_ &&
      !confirm_due_ && !key_update_dropped_ &&
      SSL_get_key_update_type(ssl_.get()) == SSL_KEY_UPDATE_NONE) {
    if (SSL_key_update(ssl_.get(), SSL_KEY_UPDATE_REQUESTED) == 1) {
      auto_key_update_ = true;
      // As in UpdateKey(): SSL_read() writes the KeyUpdate.
      ClearOut();
      if (destroyed_) return false;
      EncOut();
    }
  }
  return !destroyed_;
}

bool DTLSSession::UpdateKey(bool request_peer) {
  // As in Send(), a guard: JavaScript refuses a destroyed session first.
  if (destroyed_ || closed_) {
    THROW_ERR_INVALID_STATE(env(), "Session is closed");
    return false;
  }

  if (!handshake_complete_) {
    THROW_ERR_INVALID_STATE(
        env(), "Cannot update keys before the handshake completes");
    return false;
  }

  // DTLS 1.2 has no KeyUpdate message. Its only way to new keys is
  // renegotiation, which this module does not support.
  if (SSL_version(ssl_.get()) != DTLS1_3_VERSION) {
    THROW_ERR_INVALID_STATE(env(),
                            "Key updates require DTLS 1.3; a DTLS 1.2 "
                            "session cannot update its keys");
    return false;
  }

  // Only the client starts key updates on request. An OpenSSL 4.1 server
  // that has sent a KeyUpdate accepts nothing but its ACK until that arrives
  // (the TLS_ST_SW_KEY_UPDATE case of
  // ossl_statem_server13_read_transition()), and answers anything else -- a
  // KeyUpdate from the client included -- with unexpected_message. A server
  // drops such a KeyUpdate before OpenSSL sees it (DropPeerKeyUpdates()),
  // which is enough when the client's KeyUpdate overtakes its ACK of the
  // server's. It is not when the two KeyUpdates cross: OpenSSL moves to its
  // new sending keys as soon as it has sent a KeyUpdate, without waiting for
  // the ACK RFC 9147 section 8 requires (the TLS_ST_CW_KEY_UPDATE case of
  // ossl_statem_client13_post_work()), so an OpenSSL client acknowledges the
  // server's KeyUpdate with keys the server cannot read until it has taken
  // the client's KeyUpdate, which it cannot do while it waits for that ACK.
  // So a server never sends a KeyUpdate it was not asked for, except near
  // the AEAD usage limits (CheckUsageLimits()), where the alternative is to
  // close the session anyway.
  if (is_server_) {
    THROW_ERR_INVALID_STATE(env(),
                            "A DTLS 1.3 server cannot start a key update; "
                            "the client starts them");
    return false;
  }

  // One update at a time, until the promise for the last one settles.
  if (key_update_pending_) {
    THROW_ERR_INVALID_STATE(env(),
                            "Cannot update keys while a key update is "
                            "awaiting acknowledgement");
    return false;
  }

  // An automatic key update is in progress. It requested the server's
  // update, so it replaces everything this call would, and starting
  // another is not possible until it completes. This call completes with
  // it.
  if (auto_key_update_) {
    key_update_pending_ = true;
    Cycle();
    return true;
  }

  MarkPopErrorOnReturn mark_pop_error_on_return;

  // SSL_key_update() refuses with SSL_R_STILL_IN_INIT while a KeyUpdate this
  // side sent is waiting for its ACK. RFC 9147 section 8 forbids sending
  // another KeyUpdate before the previous one is acknowledged. A KeyUpdate
  // from an earlier call is refused above, since the promise for it says
  // when the next can be made. Any other was not the application's doing --
  // this side's answer to the server's update_requested, which the server
  // sends near the AEAD usage limits -- so the update is started once that
  // is acknowledged, and completes as if it had been started now.
  int type =
      request_peer ? SSL_KEY_UPDATE_REQUESTED : SSL_KEY_UPDATE_NOT_REQUESTED;
  if (!SSL_is_init_finished(ssl_.get()) || awaiting_peer_key_update_ ||
      confirm_due_ || key_update_dropped_) {
    deferred_key_update_ = type;
    key_update_pending_ = true;
    return true;
  }
  if (SSL_key_update(ssl_.get(), type) != 1) {
    if (ERR_GET_REASON(ERR_peek_last_error()) == SSL_R_STILL_IN_INIT) {
      THROW_ERR_INVALID_STATE(env(),
                              "Cannot update keys while a key update is "
                              "awaiting acknowledgement");
    } else {
      std::string message = FormatSSLError(SSL_ERROR_SSL);
      THROW_ERR_CRYPTO_OPERATION_FAILED(env(), message.c_str());
    }
    return false;
  }
  key_update_pending_ = true;

  // SSL_key_update() only marks the update as due; the KeyUpdate is written
  // the next time the state machine runs. Run it now rather than leaving it
  // for the next datagram or send(): SSL_read() in ClearOut() enters the
  // handshake while the connection is in init, which writes the KeyUpdate,
  // EncOut() puts it on the wire, and UpdateTimer() arms the retransmission
  // timer that resends it until the peer's ACK arrives.
  Cycle();
  return true;
}

void DTLSSession::Close() {
  if (destroyed_ || closed_) return;

  // Emitting the close below can synchronously free this session (a client
  // session that owns its endpoint tears the endpoint -- and thus itself --
  // down from the close callback), and we call Destroy() afterwards. Pin a
  // strong reference so `this` survives until we return.
  BaseObjectPtr<DTLSSession> strong_ref{this};

  MarkPopErrorOnReturn mark_pop_error_on_return;

  closed_ = true;
  state_->closing = 1;
  DTLS_STAT_RECORD_TIMESTAMP(DTLSSessionStats, closing_at);

  // Send close_notify.
  int ret = SSL_shutdown(ssl_.get());
  if (ret == 0) {
    // Need to call again for bidirectional shutdown.
    SSL_shutdown(ssl_.get());
  }
  EncOut();

  retransmit_timer_.Stop();

  state_->open = 0;

  // Detach from the endpoint's session table before notifying JS, so an
  // observer of the close (e.g. one awaiting `closed`) sees a consistent
  // session count. We stay alive via strong_ref, and endpoint_ remains valid
  // for the callback below; the Destroy() that follows clears it.
  if (auto ep = endpoint_.get()) ep->RemoveSession(remote_address_);

  // Notify JS.
  HandleScope handle_scope(env()->isolate());
  Context::Scope context_scope(env()->context());
  Local<Value> argv[] = {};
  EmitCallback(DTLS_CB_SESSION_CLOSE, 0, argv);

  // Release the remaining resources. RemoveSession above already detached us,
  // so the one inside Destroy() is a no-op.
  Destroy();
}

void DTLSSession::Destroy() {
  if (destroyed_) return;
  destroyed_ = true;
  closed_ = true;

  state_->destroyed = 1;
  DTLS_STAT_RECORD_TIMESTAMP(DTLSSessionStats, destroyed_at);
  state_->open = 0;
  state_->handshaking = 0;

  retransmit_timer_.Close();
  peer_records_.Clear();

  // A parked exception is a strong reference to a JS Error, whose stack
  // normally reaches back to this session. Nothing will emit it now.
  pending_error_.Reset();
  DiscardEarlyKeylog();
  deferred_sends_.clear();
  deferred_send_bytes_ = 0;
  out_records_.clear();
  anchor_.clear();
  key_update_datagrams_.clear();
  anchor_datagrams_.clear();
  resend_deadline_ = 0;

  // Promote to strong ref to keep endpoint alive during removal,
  // then release our weak pointer.
  BaseObjectPtr<DTLSEndpoint> ep = endpoint_;
  endpoint_.reset();
  if (ep) ep->RemoveSession(remote_address_);
}

void DTLSSession::SSLKeylogCallback(const SSL* ssl, const char* line) {
  DTLSSession* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session == nullptr || session->destroyed_) return;

  // A server keeps the client's application traffic secret for
  // DropPeerKeyUpdates(). OpenSSL logs it as it starts reading with it:
  // epoch 3 for the first, one more for each KeyUpdate from the client.
  if (session->is_server_) session->NotePeerTrafficSecret(line);

  // Not announced yet, so there is no wrapper to ask whether anything is
  // listening. Held in C++ until there is; see FlushEarlyKeylog().
  if (!session->announced_) {
    session->early_keylog_.emplace_back(line);
    return;
  }

  // `line` carries the connection's secrets. Do not copy it into the JS heap
  // unless something is actually listening -- once it is a JS string it is
  // reachable from heap snapshots, core dumps and the inspector for as long as
  // the string lives.
  if (!session->state_->has_keylog_listener) return;

  HandleScope handle_scope(session->env()->isolate());
  Context::Scope context_scope(session->env()->context());

  Local<Value> str;
  if (!ToV8Value(session->env()->context(), line).ToLocal(&str)) {
    return;
  }
  // OpenSSL calls this from ssl_log_secret while deriving the master secret,
  // so this runs inside SSL_do_handshake(). MakeCallback() would drain the
  // microtask and tick queues here, letting a tick scheduled by the handler
  // re-enter this SSL -- session.close() calls SSL_shutdown() -- part-way
  // through a handshake transition. Call() runs the handler and nothing else.
  v8::TryCatch try_catch(session->env()->isolate());
  Local<Value> argv[] = {str};
  if (session->CallCallback(DTLS_CB_SESSION_KEYLOG, 1, argv).IsEmpty() &&
      try_catch.HasCaught() && !try_catch.HasTerminated()) {
    Local<Value> exception = try_catch.Exception();
    // Must not return into OpenSSL with an exception pending.
    try_catch.Reset();
    session->SetPendingError(exception);
  }
}

void DTLSSession::NotePeerTrafficSecret(const char* line) {
  // "<label> <client random> <secret>", both in hex (NSS key log format).
  constexpr std::string_view kFirst = "CLIENT_TRAFFIC_SECRET_0 ";
  constexpr std::string_view kNext = "CLIENT_TRAFFIC_SECRET_N ";
  std::string_view view(line);
  uint64_t epoch;
  if (view.starts_with(kFirst)) {
    epoch = 3;
  } else if (view.starts_with(kNext) && peer_records_.has_secret()) {
    epoch = peer_records_.epoch() + 1;
  } else {
    return;
  }
  size_t space = view.rfind(' ');
  if (space == std::string_view::npos) return;
  std::string_view hex = view.substr(space + 1);

  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  uint8_t secret[EVP_MAX_MD_SIZE];
  size_t len = hex.size() / 2;
  if (hex.size() % 2 != 0 || len == 0 || len > sizeof(secret)) {
    peer_records_.Clear();
    return;
  }
  for (size_t i = 0; i < len; i++) {
    int hi = nibble(hex[2 * i]);
    int lo = nibble(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) {
      OPENSSL_cleanse(secret, sizeof(secret));
      peer_records_.Clear();
      return;
    }
    secret[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  peer_records_.SetSecret(epoch, secret, len);
  OPENSSL_cleanse(secret, sizeof(secret));
}

void DTLSSession::SSLMsgCallback(int write_p,
                                 int version,
                                 int content_type,
                                 const void* buf,
                                 size_t len,
                                 SSL* ssl,
                                 void* arg) {
  DTLSSession* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session == nullptr || session->destroyed_) return;
  const uint8_t* msg = static_cast<const uint8_t*>(buf);

  // Count records for the AEAD usage limits; see CheckUsageLimits().
  //
  // Every record header is reported as it is written, and every header read
  // is reported once the record's epoch is known to be one with keys, before
  // the replay check and before decryption (dtls_get_more_records() in
  // dtls_meth.c). A protected record is one with a DTLS 1.3 unified header,
  // or under DTLS 1.2 a non-zero epoch. A DTLS 1.3 record that decrypts is
  // reported once more with its inner content type
  // (tls13_common_post_process_record()); OpenSSL discards one that does
  // not without reporting anything, so the headers read and not followed by
  // that are the records that failed authentication. DTLS 1.2 reports no
  // inner content type, so there a record counts as decrypted when its
  // contents are reported -- an alert, handshake message or
  // ChangeCipherSpec here, application data in ClearOut(). A record dropped
  // as a replay, a handshake record that only repeats one already read, or
  // a DTLS 1.2 handshake message split across records counts as a failure
  // too, so the count can only err high.
  if (session->count_records_) {
    bool dtls13 = SSL_version(ssl) == DTLS1_3_VERSION;
    if (content_type == SSL3_RT_HEADER && len > 0) {
      bool is_protected =
          dtls13 ? (msg[0] & 0xe0) == 0x20
                 : len >= DTLS1_RT_HEADER_LENGTH && (msg[3] | msg[4]) != 0;
      if (is_protected) {
        if (write_p) {
          session->records_protected_++;
        } else {
          session->records_seen_++;
        }
      }
    } else if (!write_p &&
               (dtls13 ? content_type == SSL3_RT_INNER_CONTENT_TYPE
                       : content_type == SSL3_RT_ALERT ||
                             content_type == SSL3_RT_HANDSHAKE ||
                             content_type == SSL3_RT_CHANGE_CIPHER_SPEC)) {
      session->records_authenticated_++;
    }
  }

  // The write path reports every record's header just before the record is
  // written (tls_write_records_default()), then, once a whole message has
  // been written, the message itself (dtls1_do_write()). A KeyUpdate and an
  // ACK each fit in one record, so the record reported last is theirs.
  if (write_p && session->track_records_) {
    if (content_type == SSL3_RT_HEADER) {
      if (len > sizeof(OutRecord::header)) return;
      // EncOut() drains the queue on every pass, so it only grows if
      // records stop matching; then it is of no use anyway.
      if (session->out_records_.size() >= 1024) session->out_records_.clear();
      OutRecord rec{};
      memcpy(rec.header, msg, len);
      rec.header_len = len;
      rec.epoch = session->write_epoch_;
      rec.kind = OutRecord::Kind::kOther;
      session->out_records_.push_back(rec);
      return;
    }
    if (content_type == SSL3_RT_ACK) {
      if (!session->out_records_.empty()) {
        session->out_records_.back().kind = OutRecord::Kind::kAck;
      }
      return;
    }
  }

  // A received ACK lists record numbers: a 16-bit length, then a 64-bit
  // epoch and a 64-bit sequence number for each (RFC 9147 section 7). The
  // only records of this session's that the peer acknowledges at the epoch
  // its latest KeyUpdate went out under are that KeyUpdate and its
  // retransmissions, so any entry at that epoch shows the peer has it.
  if (!write_p && content_type == SSL3_RT_ACK) {
    if (!session->key_update_unproven_ || len < 2) return;
    size_t body = std::min<size_t>((msg[0] << 8) | msg[1], len - 2);
    for (size_t off = 2; off + 16 <= body + 2; off += 16) {
      uint64_t epoch = 0;
      for (size_t i = 0; i < 8; i++) epoch = (epoch << 8) | msg[off + i];
      if (epoch == session->key_update_epoch_) {
        session->key_update_unproven_ = false;
        session->key_update_dropped_ = false;
        session->resend_deadline_ = 0;
        break;
      }
    }
    return;
  }

  if (content_type != SSL3_RT_HANDSHAKE || len < DTLS1_HM_HEADER_LENGTH) return;

  // Any other new post-handshake message read to completion empties
  // OpenSSL's retransmission queue; see key_update_dropped_. The peer's
  // answer to a requested KeyUpdate shows it has the KeyUpdate; anything
  // else leaves that unknown.
  if (!write_p && session->key_update_unproven_ &&
      (msg[0] == SSL3_MT_NEWSESSION_TICKET || msg[0] == SSL3_MT_KEY_UPDATE)) {
    if (msg[0] == SSL3_MT_KEY_UPDATE && session->awaiting_peer_key_update_) {
      session->key_update_unproven_ = false;
      session->key_update_dropped_ = false;
      session->resend_deadline_ = 0;
    } else {
      session->key_update_dropped_ = true;
    }
  }

  if (msg[0] != SSL3_MT_KEY_UPDATE) return;

  if (write_p) {
    // A retransmission is reported again, with the message_seq it was first
    // sent with (bytes 4 and 5 of the handshake header). A new KeyUpdate
    // always carries a new one.
    uint16_t seq = static_cast<uint16_t>((msg[4] << 8) | msg[5]);
    bool retransmission =
        session->key_update_sent_ && seq == session->key_update_seq_;
    if (!retransmission) {
      // The KeyUpdate itself is protected with the keys it replaces;
      // everything after it with the next ones.
      session->key_update_epoch_ = session->write_epoch_;
      session->write_epoch_++;
      session->records_protected_ = 0;
    }
    if (session->track_records_ && !session->out_records_.empty()) {
      OutRecord& rec = session->out_records_.back();
      rec.kind = OutRecord::Kind::kKeyUpdate;
      rec.epoch = session->key_update_epoch_;
    }
    if (retransmission) return;
    session->key_update_sent_ = true;
    session->key_update_seq_ = seq;
    session->key_update_unproven_ = true;
    session->key_update_dropped_ = false;
    session->resend_deadline_ = 0;
    // Anchors belong to the KeyUpdate sent to recover a dropped one.
    if (!session->recovering_) session->anchor_datagrams_.clear();
    if (len > DTLS1_HM_HEADER_LENGTH &&
        msg[DTLS1_HM_HEADER_LENGTH] == SSL_KEY_UPDATE_REQUESTED) {
      session->awaiting_peer_key_update_ = true;
    }
    IncrementStat<DTLSSessionStats, &DTLSSessionStats::key_updates_sent>(
        session->stats_.Data());
  } else {
    // Reported once per message: OpenSSL calls this for a received handshake
    // message only after it has been accepted in sequence, so a
    // retransmitted KeyUpdate that has already been processed is not counted
    // again.
    //
    // A client that asked for this one confirms it; see
    // ConfirmPeerKeyUpdate().
    if (session->awaiting_peer_key_update_ && !session->is_server_) {
      session->confirm_due_ = true;
    }
    session->awaiting_peer_key_update_ = false;
    // The records read after this are protected with the peer's next keys.
    session->rejected_before_ += session->CurrentRejections();
    session->records_seen_ = 0;
    session->records_authenticated_ = 0;
    // The ACK OpenSSL writes for this goes in front of this side's next
    // KeyUpdate.
    session->capture_anchor_ = true;
    IncrementStat<DTLSSessionStats, &DTLSSessionStats::key_updates_received>(
        session->stats_.Data());
  }
}

void DTLSSession::EmitSendError() {
  if (send_error_ == 0 || destroyed_) return;
  int err = send_error_;
  send_error_ = 0;

  HandleScope handle_scope(env()->isolate());
  Local<Value> message;
  if (!ToV8Value(env()->context(), uv_strerror(err)).ToLocal(&message)) {
    return;
  }
  Local<Value> argv[] = {message};
  EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
}

void DTLSSession::EmitSessionTicket() {
  // One call for each ticket, as documented, even when a pass read several.
  HandleScope handle_scope(env()->isolate());
  while (tickets_pending_ > 0 && !destroyed_ && announced_) {
    tickets_pending_--;
    Local<Value> argv[] = {};
    EmitCallback(DTLS_CB_SESSION_TICKET, 0, argv);
  }
}

void DTLSSession::EmitKeyUpdate() {
  // The ACK has been processed once the connection is out of init. Waiting
  // for that rather than watching for the ACK itself also covers a peer's
  // KeyUpdate crossing ours, after which OpenSSL no longer waits for it.
  //
  // An update that requested the peer's also waits for that to arrive. The
  // ACK for it goes out in the same pass, so the peer is no longer waiting
  // on anything from this side when the promise settles and another update
  // can safely be started; see UpdateKey(). A peer may ignore the request
  // only at the RFC 9147 section 8 epoch limit, 2^48 updates away.
  if (destroyed_ || awaiting_peer_key_update_ || confirm_due_ ||
      key_update_dropped_ || !SSL_is_init_finished(ssl_.get()) ||
      deferred_key_update_ != SSL_KEY_UPDATE_NONE) {
    return;
  }
  // The same point completes an automatic key update.
  auto_key_update_ = false;
  if (!key_update_pending_) return;
  key_update_pending_ = false;
  HandleScope handle_scope(env()->isolate());
  Local<Value> argv[] = {};
  EmitCallback(DTLS_CB_SESSION_KEY_UPDATE, 0, argv);
}

void DTLSSession::EmitPendingError() {
  if (pending_error_.IsEmpty() || destroyed_) return;
  HandleScope handle_scope(env()->isolate());
  Local<Value> argv[] = {pending_error_.Get(env()->isolate())};
  pending_error_.Reset();
  EmitCallback(DTLS_CB_SESSION_ERROR, 1, argv);
}

MaybeLocal<Value> DTLSSession::CallCallback(int cb_index,
                                            int argc,
                                            Local<Value>* argv) {
  auto ep = endpoint_.get();
  if (ep == nullptr) return MaybeLocal<Value>();
  Local<Function> cb = ep->GetCallback(cb_index);
  if (cb.IsEmpty()) return MaybeLocal<Value>();

  return cb->Call(env()->context(), object(), argc, argv);
}

MaybeLocal<Value> DTLSSession::EmitCallback(int cb_index,
                                            int argc,
                                            Local<Value>* argv) {
  auto ep = endpoint_.get();
  if (ep == nullptr) return MaybeLocal<Value>();
  Local<Function> cb = ep->GetCallback(cb_index);
  if (cb.IsEmpty()) return MaybeLocal<Value>();

  return MakeCallback(cb, argc, argv);
}

// --- JS binding methods ---

void DTLSSession::DoStart(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  session->Start();
}

void DTLSSession::DoSend(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());

  // Any view over bytes, not only a Buffer. Buffer::HasInstance() is true for
  // every TypedArray, but a DataView is not one, and the rest of this module
  // -- exportKeyingMaterial(), the PSK key -- already takes both.
  if (!args[0]->IsArrayBufferView()) {
    return THROW_ERR_INVALID_ARG_TYPE(session->env(),
                                      "data must be a TypedArray or DataView");
  }

  ArrayBufferViewContents<uint8_t> view(args[0].As<ArrayBufferView>());
  const uint8_t* data = view.data();
  size_t len = view.length();

  int written = session->Send(data, len);
  if (written < 0) return;  // Send() has thrown.
  args.GetReturnValue().Set(written);
}

void DTLSSession::DoUpdateKey(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  session->UpdateKey(args[0]->IsTrue());
}

void DTLSSession::DoClose(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  session->Close();
}

void DTLSSession::DoDestroy(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  session->Destroy();
}

void DTLSSession::GetState(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  args.GetReturnValue().Set(session->state_.GetArrayBuffer());
}

void DTLSSession::GetStats(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  args.GetReturnValue().Set(session->stats_.GetArrayBuffer());
}

void DTLSSession::GetRemoteAddress(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  Environment* env = session->env();

  Local<Object> obj;
  if (session->remote_address_.ToJS(env).ToLocal(&obj)) {
    args.GetReturnValue().Set(obj);
  }
}

void DTLSSession::GetProtocol(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());

  const char* version = SSL_get_version(session->ssl_.get());
  Local<Value> str;
  if (!ToV8Value(session->env()->context(), version).ToLocal(&str)) {
    return;
  }
  args.GetReturnValue().Set(str);
}

void DTLSSession::GetCipher(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  Environment* env = session->env();

  args.GetReturnValue().Set(
      crypto::GetCipherInfo(env, session->ssl_).FromMaybe(Local<Object>()));
}

void DTLSSession::GetPeerCertificate(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  Environment* env = session->env();

  MarkPopErrorOnReturn mark_pop_error_on_return;

  X509* peer_cert = SSL_get0_peer_certificate(session->ssl_.get());
  if (peer_cert == nullptr) return;

  // Return the PEM-encoded certificate. This is the leaf only; the chain and
  // the parsed fields node:tls exposes are not available here.
  auto bio = ncrypto::BIOPointer::NewMem();
  if (!bio) return;

  if (PEM_write_bio_X509(bio.get(), peer_cert)) {
    char* data;
    long len = BIO_get_mem_data(bio.get(), &data);  // NOLINT(runtime/int)
    Local<Value> str;
    if (len > 0 &&
        ToV8Value(env->context(), std::string_view(data, len)).ToLocal(&str)) {
      args.GetReturnValue().Set(str);
    }
  }
}

void DTLSSession::GetPeerX509Certificate(
    const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  Environment* env = session->env();

  MarkPopErrorOnReturn mark_pop_error_on_return;

  // The two sides need different handling: SSL_get_peer_cert_chain() omits
  // the peer's leaf on the server but includes it on the client, and this
  // flag is what tells X509Certificate which it is dealing with. Getting it
  // wrong drops or duplicates the leaf rather than failing outright.
  auto flag = session->is_server_
                  ? crypto::X509Certificate::GetPeerCertificateFlag::SERVER
                  : crypto::X509Certificate::GetPeerCertificateFlag::NONE;

  Local<Object> cert;
  if (crypto::X509Certificate::GetPeerCert(env, session->ssl_, flag)
          .ToLocal(&cert)) {
    args.GetReturnValue().Set(cert);
  }
}

void DTLSSession::GetALPNProtocol(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());

  const unsigned char* alpn = nullptr;
  unsigned int alpn_len = 0;
  SSL_get0_alpn_selected(session->ssl_.get(), &alpn, &alpn_len);

  if (alpn == nullptr || alpn_len == 0) return;

  Local<Value> str;
  if (!ToV8Value(
           session->env()->context(),
           std::string_view(reinterpret_cast<const char*>(alpn), alpn_len))
           .ToLocal(&str)) {
    return;
  }
  args.GetReturnValue().Set(str);
}

void DTLSSession::ExportKeyingMaterial(
    const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  Environment* env = session->env();

  // The JS wrapper validates these; a bad value here is a bug on our side, not
  // a user error. Int32Value(...).FromJust() used to accept a negative length
  // straight into std::vector's constructor, which aborted the process.
  CHECK(args[0]->IsUint32());
  CHECK(args[1]->IsString());

  uint32_t length = args[0].As<Uint32>()->Value();
  Utf8Value label(env->isolate(), args[1]);

  const uint8_t* context_value = nullptr;
  size_t context_len = 0;
  bool use_context = false;

  if (args.Length() > 2 && Buffer::HasInstance(args[2])) {
    context_value = reinterpret_cast<const uint8_t*>(Buffer::Data(args[2]));
    context_len = Buffer::Length(args[2]);
    use_context = true;
  }

  MarkPopErrorOnReturn mark_pop_error_on_return;

  // The DTLS 1.3 exporter is HKDF-Expand-Label (RFC 8446 section 7.5), which
  // cannot produce more than 255 hash lengths of output: 8160 bytes under a
  // SHA-256 suite, 12240 under SHA-384. Reported as the range error it is
  // rather than as OpenSSL's bare failure.
  if (SSL_version(session->ssl_.get()) == DTLS1_3_VERSION) {
    const SSL_CIPHER* cipher = SSL_get_current_cipher(session->ssl_.get());
    const EVP_MD* md =
        cipher != nullptr ? SSL_CIPHER_get_handshake_digest(cipher) : nullptr;
    if (md != nullptr) {
      const uint32_t max = 255 * static_cast<uint32_t>(EVP_MD_get_size(md));
      if (length > max) {
        return THROW_ERR_OUT_OF_RANGE(
            env,
            "The value of \"length\" is out of range. It must be <= %u "
            "under DTLS 1.3 with %s. Received %u",
            max,
            SSL_CIPHER_get_name(cipher),
            length);
      }
    }
  }

  std::vector<uint8_t> out(length);
  int ret = SSL_export_keying_material(session->ssl_.get(),
                                       out.data(),
                                       length,
                                       *label,
                                       label.length(),
                                       context_value,
                                       context_len,
                                       use_context ? 1 : 0);

  if (ret != 1) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "SSL_export_keying_material failed");
  }

  Local<Object> buf;
  if (!Buffer::Copy(env, reinterpret_cast<const char*>(out.data()), length)
           .ToLocal(&buf)) {
    return;
  }
  args.GetReturnValue().Set(buf);
}

void DTLSSession::GetSRTPProfile(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());

  const SRTP_PROTECTION_PROFILE* profile =
      SSL_get_selected_srtp_profile(session->ssl_.get());

  if (profile == nullptr) return;

  Local<Value> str;
  if (!ToV8Value(session->env()->context(), profile->name).ToLocal(&str)) {
    return;
  }
  args.GetReturnValue().Set(str);
}

void DTLSSession::GetVerifyError(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());

  MarkPopErrorOnReturn mark_pop_error_on_return;

  // Nothing has been verified before the handshake completes, and asking is
  // not merely meaningless but fatal: with no negotiated cipher,
  // SSL_get_current_cipher() is NULL and SSL_CIPHER_get_auth_nid(), which
  // ncrypto calls to allow for PSK, dereferences it without checking. The
  // session reaches JavaScript before its handshake runs, so this is
  // reachable from the listen() callback.
  if (!session->handshake_complete_) {
    args.GetReturnValue().Set(FIXED_ONE_BYTE_STRING(session->env()->isolate(),
                                                    "HANDSHAKE_INCOMPLETE"));
    return;
  }

  long verify_error = session->PeerVerifyResult();  // NOLINT(runtime/int)

  // undefined means authorized; anything else is the short error code, e.g.
  // "UNABLE_TO_GET_ISSUER_CERT" or "CERT_HAS_EXPIRED".
  if (verify_error == X509_V_OK) return;

  const char* code = ncrypto::X509Pointer::ErrorCode(verify_error);
  Local<Value> str;
  if (!ToV8Value(session->env()->context(), code).ToLocal(&str)) {
    return;
  }
  args.GetReturnValue().Set(str);
}

void DTLSSession::GetServername(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());

  const char* servername =
      SSL_get_servername(session->ssl_.get(), TLSEXT_NAMETYPE_host_name);
  if (servername == nullptr) return;

  Local<Value> str;
  if (!ToV8Value(session->env()->context(), servername).ToLocal(&str)) {
    return;
  }
  args.GetReturnValue().Set(str);
}

void DTLSSession::GetSession(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  Environment* env = session->env();

  if (!session->ssl_) return;

  // SSL_get1_session() takes a reference, which the pointer releases.
  ncrypto::SSLSessionPointer sess(SSL_get1_session(session->ssl_.get()));
  if (!sess) return;

  // A DTLS 1.3 connection has a session as soon as the handshake completes,
  // but nothing to resume it with until the server's NewSessionTicket
  // arrives. Handing that out would look like a ticket and buy a full
  // handshake.
  if (!SSL_SESSION_is_resumable(sess.get())) return;

  int size = i2d_SSL_SESSION(sess.get(), nullptr);
  if (size <= 0) return;

  auto store = ArrayBuffer::NewBackingStore(env->isolate(), size);
  unsigned char* p = static_cast<unsigned char*>(store->Data());
  if (i2d_SSL_SESSION(sess.get(), &p) <= 0) return;

  Local<ArrayBuffer> buffer =
      ArrayBuffer::New(env->isolate(), std::move(store));
  args.GetReturnValue().Set(Uint8Array::New(buffer, 0, size));
}

void DTLSSession::WasReused(const FunctionCallbackInfo<Value>& args) {
  DTLSSession* session;
  ASSIGN_OR_RETURN_UNWRAP(&session, args.This());
  if (!session->ssl_) return;
  args.GetReturnValue().Set(SSL_session_reused(session->ssl_.get()) == 1);
}

void DTLSSession::SetSNIContext(DTLSContext* context) {
  sni_context_ = BaseObjectPtr<DTLSContext>(context);
}

void DTLSSession::SetPendingError(Local<Value> error) {
  pending_error_.Reset(env()->isolate(), error);
}

void DTLSSession::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackField("pending_error", pending_error_);
  tracker->TrackField("remote_address", remote_address_);
  tracker->TrackField("context", context_);
  tracker->TrackField("sni_context", sni_context_);
  tracker->TrackFieldWithSize("deferred_sends", deferred_send_bytes_);
}

}  // namespace dtls
}  // namespace node

#endif  // HAVE_OPENSSL && HAVE_DTLS
