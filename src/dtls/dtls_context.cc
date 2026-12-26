#include "dtls_context.h"
#include "dtls_session.h"

#if HAVE_OPENSSL && HAVE_DTLS

#include <base_object-inl.h>
#include <crypto/crypto_bio.h>
#include <crypto/crypto_client_hello.h>
#include <crypto/crypto_context.h>
#include <crypto/crypto_tls_certificates.h>
#include <crypto/crypto_util.h>
#include <env-inl.h>
#include <memory_tracker-inl.h>
#include <node_errors.h>
#include <node_sockaddr-inl.h>
#include <util-inl.h>
#include <uv.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/srtp.h>
#include <openssl/ssl.h>

#include <cstring>

#include "simdutf.h"

namespace node {

using v8::Array;
using v8::ArrayBufferView;
using v8::Context;
using v8::Exception;
using v8::Function;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Int32;
using v8::Isolate;
using v8::Local;
using v8::Object;
using v8::String;
using v8::TryCatch;
using v8::Undefined;
using v8::Value;

namespace dtls {

namespace {
// The cookie secret is 32 bytes (256 bits), generated once per context and
// not rotated. Rotation would need the previous secret kept alive to validate
// cookies already in flight, which is the job the time window below already
// does: a cookie stops verifying once its window passes, whatever the secret.
// A fresh secret is generated on every context, so a restart invalidates
// outstanding cookies too.
constexpr size_t kCookieSecretLen = 32;
// Cookies are bound to a coarse time window so they expire. A cookie is
// accepted for the window it was minted in and the immediately preceding one,
// giving ~30-60s of validity -- ample for the cookie exchange while bounding
// how long a captured cookie can be replayed.
constexpr uint64_t kCookieWindowNs = 30ull * 1000 * 1000 * 1000;
// What ComputeCookie() produces: an HMAC-SHA256.
constexpr size_t kCookieLen = SHA256_DIGEST_LENGTH;
}  // namespace

DTLSContext::DTLSContext(Environment* env,
                         Local<Object> wrap,
                         ncrypto::SSLCtxPointer ctx,
                         bool is_server)
    : BaseObject(env, wrap),
      ctx_(std::move(ctx)),
      is_server_(is_server),
      cookie_secret_(kCookieSecretLen) {
  MakeWeak();

  // Generate random cookie secret for HMAC-based cookie generation.
  CHECK_EQ(RAND_bytes(cookie_secret_.data(), kCookieSecretLen), 1);

  // Cookie generate/verify callbacks are registered on the SSL_CTX so they
  // are inherited by all SSL objects created from it. However, we do NOT set
  // SSL_OP_COOKIE_EXCHANGE on the context -- DTLSv1_listen() sets this option
  // automatically on the per-SSL object when it runs (see d1_lib.c:804 in
  // OpenSSL). This is important: if SSL_OP_COOKIE_EXCHANGE were set on the
  // context, any SSL created from it would attempt a fresh cookie exchange,
  // which is wrong for session SSLs that have already completed cookie
  // verification via DTLSv1_listen().
  SSL_CTX_set_cookie_generate_cb(ctx_.get(), CookieGenerateCallback);
  SSL_CTX_set_cookie_verify_cb(ctx_.get(), CookieVerifyCallback);

  // Keylog is a per-SSL_CTX setting, so register it once here rather than
  // re-registering it from every session constructor. The callback is inert
  // unless the session it resolves to has a keylog listener, so installing it
  // unconditionally costs nothing and no secret reaches the JS heap uninvited.
  SSL_CTX_set_keylog_callback(ctx_.get(), DTLSSession::SSLKeylogCallback);

  // Store pointer to this context in the SSL_CTX app data for callbacks.
  SSL_CTX_set_app_data(ctx_.get(), this);
}

void DTLSContext::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackFieldWithSize("cookie_secret", cookie_secret_.size());
  tracker->TrackFieldWithSize("alpn_protos", alpn_protos_.size());
  size_t psk_size = 0;
  for (const auto& [identity, key] : psk_identities_) {
    psk_size += identity.size() + key.key.size();
  }
  tracker->TrackFieldWithSize("psk_identities", psk_size);
  tracker->TrackFieldWithSize("psk_client_key", psk_client_key_.key.size());
  // Strong references to JavaScript functions held by a weak object. A
  // callback that closes over the server, which is the usual way to write
  // one, is a cycle through C++ that a heap snapshot cannot otherwise show.
  tracker->TrackField("psk_callback", psk_callback_);
  tracker->TrackField("sni_callback", sni_callback_);
  tracker->TrackField("sni_contexts", sni_contexts_);
}

// SSL ex_data slot holding the DTLSContext an SSL was created from, for the
// PSK callbacks, which unlike the ALPN and SNI ones have no argument of their
// own.
//
// On the SSL and not the SSL_CTX. SSL_set_SSL_CTX(), which is how SNI selects
// an identity, reassigns ssl->ctx but does not re-copy the PSK callbacks --
// those were installed on the SSL by SSL_new() and stay. Looking the context
// up through SSL_get_SSL_CTX() therefore found whichever context SNI had
// switched to, which is not the one whose PSK configuration is in force and
// is usually not configured for PSK at all.
static int PSKContextIndex() {
  static const int index =
      SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
  return index;
}

void DTLSContext::BindToSSL(SSL* ssl) {
  SSL_set_ex_data(ssl, PSKContextIndex(), this);
}

static int PendingStateIndex() {
  static const int index =
      SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
  return index;
}

void DTLSContext::SetPendingState(SSL* ssl, PendingHandshakeState* state) {
  SSL_set_ex_data(ssl, PendingStateIndex(), state);
}

PendingHandshakeState* DTLSContext::GetPendingState(SSL* ssl) {
  return static_cast<PendingHandshakeState*>(
      SSL_get_ex_data(ssl, PendingStateIndex()));
}

bool IsDTLS13Supported() {
  static const bool supported = [] {
    unsigned major = OPENSSL_version_major();
    unsigned minor = OPENSSL_version_minor();
    unsigned patch = OPENSSL_version_patch();
    if (major != 4) return major > 4;
    if (minor != 1) return minor > 1;
    return patch >= 1;
  }();
  return supported;
}

bool DTLSContext::AllowsDTLS13() const {
  // 0 is "no upper bound", which for this build means DTLS 1.3. DTLS version
  // numbers count down, so a numerically smaller one is newer.
  int max = SSL_CTX_get_max_proto_version(ctx_.get());
  return max == 0 || max <= DTLS1_3_VERSION;
}

bool DTLSContext::IsUnvalidatedPeer(SSL* ssl) {
  // A pending handshake has no session yet. A session promoted from one has
  // been handed its second ClientHello but may not have verified the cookie
  // in it -- a retransmitted first ClientHello is let through too.
  auto* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session == nullptr) return GetPendingState(ssl) != nullptr;
  return !session->address_validated();
}

int DTLSContext::NewSessionCallback(SSL* ssl, SSL_SESSION* sess) {
  auto* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session != nullptr) session->OnNewSessionTicket(sess);
  // Not taking the reference: the session keeps a copy.
  return 0;
}

int DTLSContext::ClientHelloCallback(SSL* ssl, int* al, void* arg) {
  // Only a bare pending handshake is suspended, and only once it has sent
  // its cookie: the first ClientHello has to run through to produce the
  // HelloVerifyRequest or HelloRetryRequest. Once the endpoint has wrapped
  // the SSL in a session, the resumed handshake comes straight back here and
  // carries on.
  PendingHandshakeState* pending = GetPendingState(ssl);
  if (pending != nullptr && pending->cookie_sent &&
      SSL_get_app_data(ssl) == nullptr) {
    return SSL_CLIENT_HELLO_RETRY;
  }
  // After the suspension above, so that a ClientHello is resolved once, on
  // the pass that goes on to process it.
  ResolvePSKOffer(ssl);
  return SSL_CLIENT_HELLO_SUCCESS;
}

// SSL ex_data slot holding the DTLS 1.3 pre-shared key of the ClientHello
// being processed (server) or the identity just offered (client). Freed with
// the SSL.
struct PSKOffer {
  std::string identity;
  ncrypto::SSLSessionPointer session;
  // A server's key the psk callback gave, and the random of the ClientHello
  // it was given for; see ResolvePSKOffer().
  bool from_callback = false;
  unsigned char client_random[SSL3_RANDOM_SIZE] = {};
};

static void FreePSKOffer(void* parent,
                         void* ptr,
                         CRYPTO_EX_DATA* ad,
                         int idx,
                         long argl,  // NOLINT(runtime/int) -- OpenSSL's type
                         void* argp) {
  delete static_cast<PSKOffer*>(ptr);
}

static int PSKOfferIndex() {
  static const int index =
      SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, FreePSKOffer);
  return index;
}

static PSKOffer* GetPSKOffer(SSL* ssl, bool create) {
  auto* offer = static_cast<PSKOffer*>(SSL_get_ex_data(ssl, PSKOfferIndex()));
  if (offer == nullptr && create) {
    offer = new PSKOffer();
    if (SSL_set_ex_data(ssl, PSKOfferIndex(), offer) != 1) {
      delete offer;
      return nullptr;
    }
  }
  return offer;
}

static int PSKHashNid(PSKHash hash) {
  return hash == PSKHash::kSHA384 ? NID_sha384 : NID_sha256;
}

// (D)TLS 1.3 suites name no key exchange; every earlier one does.
static bool IsDTLS13Suite(const SSL_CIPHER* cipher) {
  return SSL_CIPHER_get_kx_nid(cipher) == NID_kx_any;
}

static int SuiteHashNid(const SSL_CIPHER* cipher) {
  const EVP_MD* md = SSL_CIPHER_get_handshake_digest(cipher);
  return md != nullptr ? EVP_MD_get_type(md) : NID_undef;
}

// An external PSK as OpenSSL's DTLS 1.3 code wants it: a session whose
// cipher fixes the key's hash. Which suite of that hash does not matter;
// OpenSSL only compares hashes, and the legacy callbacks' SHA-256 key is the
// same session with TLS_AES_128_GCM_SHA256.
static SSL_SESSION* NewPSKSession(SSL* ssl, const PSKKey& key) {
  const unsigned char id[2] = {
      0x13, static_cast<unsigned char>(key.hash == PSKHash::kSHA384 ? 2 : 1)};
  const SSL_CIPHER* cipher = SSL_CIPHER_find(ssl, id);
  ncrypto::SSLSessionPointer session(SSL_SESSION_new());
  if (cipher == nullptr || !session ||
      SSL_SESSION_set1_master_key(
          session.get(), key.key.data(), key.key.size()) != 1 ||
      SSL_SESSION_set_cipher(session.get(), cipher) != 1 ||
      SSL_SESSION_set_protocol_version(session.get(), DTLS1_3_VERSION) != 1) {
    return nullptr;
  }
  return session.release();
}

// Narrow the server's DTLS 1.3 suites to those using |nid|, provided the
// client offered at least one of them. Without this a server holding a
// certificate commits -- in the HelloRetryRequest, before it has looked at
// the key -- to whichever suite the client listed first, and a key bound to
// another hash is then ignored. A client offering no suite the key can be
// used with is left alone: it may still be served with the certificate.
static void PreferSuitesForHash(SSL* ssl, int nid) {
  const unsigned char* offered = nullptr;
  size_t offered_len = SSL_client_hello_get0_ciphers(ssl, &offered);

  auto client_offered = [&](const SSL_CIPHER* cipher) {
    uint16_t id = SSL_CIPHER_get_protocol_id(cipher);
    for (size_t i = 0; i + 1 < offered_len; i += 2) {
      if (((offered[i] << 8) | offered[i + 1]) == id) return true;
    }
    return false;
  };

  std::string names;
  STACK_OF(SSL_CIPHER)* ciphers = SSL_get_ciphers(ssl);
  for (int i = 0; i < sk_SSL_CIPHER_num(ciphers); i++) {
    const SSL_CIPHER* cipher = sk_SSL_CIPHER_value(ciphers, i);
    if (!IsDTLS13Suite(cipher) || SuiteHashNid(cipher) != nid ||
        !client_offered(cipher)) {
      continue;
    }
    if (!names.empty()) names += ':';
    names += SSL_CIPHER_get_name(cipher);
  }
  if (!names.empty()) SSL_set_ciphersuites(ssl, names.c_str());
}

// A server that can choose DTLS 1.3. Only a DTLS 1.3 ClientHello carries a
// pre_shared_key extension, but the version has not been chosen yet when it
// is read. A server that cannot choose 1.3 would otherwise run the callback
// for a key it then asks for again under 1.2.
static bool MayChooseDTLS13(SSL* ssl) {
  int max = SSL_get_max_proto_version(ssl);
  return max == 0 || max <= DTLS1_3_VERSION;
}

// The identities a DTLS 1.3 ClientHello's pre_shared_key extension offers
// that could be the application's, in order.
static std::vector<std::string_view> OfferedPSKIdentities(SSL* ssl) {
  std::vector<std::string_view> identities;
  const unsigned char* ext = nullptr;
  size_t ext_len = 0;
  if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_psk, &ext, &ext_len) != 1) {
    return identities;
  }

  // struct { opaque identity<1..2^16-1>; uint32 obfuscated_ticket_age; }
  // PskIdentity; preceded by the length of the list (RFC 8446 4.2.11).
  // A malformed extension is left for OpenSSL to reject.
  if (ext_len < 2) return identities;
  size_t list_len = (ext[0] << 8) | ext[1];
  if (list_len > ext_len - 2) return identities;
  const unsigned char* p = ext + 2;
  const unsigned char* end = p + list_len;

  // The same bound OpenSSL applies when it walks the list itself.
  constexpr int kMaxIdentities = 16;
  for (int n = 0; n < kMaxIdentities && end - p >= 2; n++) {
    size_t id_len = (p[0] << 8) | p[1];
    p += 2;
    if (static_cast<size_t>(end - p) < id_len + 4) break;
    std::string_view identity(reinterpret_cast<const char*>(p), id_len);
    p += id_len + 4;

    // Resumption tickets share the list, ahead of the client's own key, and
    // are not the application's to look up. Nothing marks them as tickets, and
    // they can be shorter than the longest identity, but they are random
    // bytes: practically never the valid UTF-8 that every identity the
    // application can know is, in the map or as the callback is given it.
    if (id_len == 0 || id_len > PSK_MAX_IDENTITY_LEN ||
        !simdutf::validate_utf8(identity.data(), identity.size())) {
      continue;
    }
    identities.push_back(identity);
  }
  return identities;
}

// The hash the client bound |identity| to, read from the length of its
// binder: an HMAC with the key's hash (RFC 8446 section 4.2.11.2). The client
// commits to it before the server has said anything, so it can steer the
// server's choice of cipher suite without the server knowing the key.
// |identity| is one OfferedPSKIdentities() returned, a view into the
// extension. NID_undef if the binder cannot be found or has another length.
static int OfferedBinderHashNid(SSL* ssl, std::string_view identity) {
  const unsigned char* ext = nullptr;
  size_t ext_len = 0;
  if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_psk, &ext, &ext_len) != 1 ||
      ext_len < 2) {
    return NID_undef;
  }
  size_t list_len = (ext[0] << 8) | ext[1];
  if (list_len > ext_len - 2) return NID_undef;
  const unsigned char* p = ext + 2;
  const unsigned char* end = p + list_len;

  // Its position in the list, counting the tickets OfferedPSKIdentities()
  // leaves out: there is a binder for every identity.
  size_t index = 0;
  for (;; index++) {
    if (end - p < 2) return NID_undef;
    size_t id_len = (p[0] << 8) | p[1];
    p += 2;
    if (static_cast<size_t>(end - p) < id_len + 4) return NID_undef;
    if (reinterpret_cast<const char*>(p) == identity.data()) break;
    p += id_len + 4;
  }

  // PskBinderEntry binders<33..2^16-1>, each opaque binder<32..255>.
  p = end;
  end = ext + ext_len;
  if (end - p < 2) return NID_undef;
  size_t binders_len = (p[0] << 8) | p[1];
  p += 2;
  if (binders_len > static_cast<size_t>(end - p)) return NID_undef;
  end = p + binders_len;
  for (size_t i = 0;; i++) {
    if (p >= end) return NID_undef;
    size_t binder_len = *p++;
    if (binder_len > static_cast<size_t>(end - p)) return NID_undef;
    if (i == index) {
      if (binder_len == SHA256_DIGEST_LENGTH) return NID_sha256;
      if (binder_len == SHA384_DIGEST_LENGTH) return NID_sha384;
      return NID_undef;
    }
    p += binder_len;
  }
}

// Narrow the suites as PreferSuitesForHash() does, unless a HelloRetryRequest
// has already committed to one. OpenSSL refuses a second ClientHello whose
// suite differs from it as an illegal parameter; left alone, a key of the
// wrong hash is ignored instead, as it would be without a retry.
static void SteerSuites(SSL* ssl, int nid) {
  if (SSL_get_pending_cipher(ssl) == nullptr) PreferSuitesForHash(ssl, nid);
}

void DTLSContext::InstallPSKOffer(SSL* ssl,
                                  std::string_view identity,
                                  const PSKKey& key) {
  SSL_SESSION* session = NewPSKSession(ssl, key);
  if (session == nullptr) return;
  PSKOffer* offer = GetPSKOffer(ssl, true);
  if (offer == nullptr) {
    SSL_SESSION_free(session);
    return;
  }
  offer->identity.assign(identity);
  offer->session.reset(session);
  SteerSuites(ssl, PSKHashNid(key.hash));
}

void DTLSContext::ResolvePSKOffer(SSL* ssl) {
  // Each ClientHello is answered afresh, except that an answer the callback
  // gave for an unvalidated one is kept for the next ClientHello of the same
  // handshake, below.
  PSKOffer* offer = GetPSKOffer(ssl, false);
  PSKOffer previous;
  if (offer != nullptr) {
    previous = std::move(*offer);
    *offer = PSKOffer();
  }

  DTLSContext* ctx = FromSSL(ssl);
  if (ctx == nullptr || !ctx->is_server_) return;
  if (ctx->psk_identities_.empty() && ctx->psk_callback_.IsEmpty()) return;
  if (!MayChooseDTLS13(ssl)) return;

  std::vector<std::string_view> identities = OfferedPSKIdentities(ssl);
  if (identities.empty()) return;

  // The map first, for every identity offered: it runs no JavaScript.
  for (std::string_view identity : identities) {
    auto it = ctx->psk_identities_.find(std::string(identity));
    if (it != ctx->psk_identities_.end()) {
      InstallPSKOffer(ssl, identity, it->second);
      return;
    }
  }
  if (ctx->psk_callback_.IsEmpty()) return;

  // The callback is application code, possibly costly, and a ClientHello
  // from a peer that has not shown it receives at its address can come from
  // anyone who can reach the port, as often as they like. So it is asked
  // only once the cookie has come back -- under DTLS 1.3 the second
  // ClientHello, with the cookie in it checked here, before OpenSSL checks
  // it after this callback. A retransmitted first ClientHello reaching a
  // session promoted from a pending handshake is still unvalidated.
  PendingHandshakeState* pending = GetPendingState(ssl);
  bool unvalidated = IsUnvalidatedPeer(ssl) && !HelloCookieMatches(ssl);
  if (unvalidated) {
    // OpenSSL processes the first ClientHello in full to produce the
    // HelloRetryRequest, and with no key for its pre-shared key falls back
    // to the certificate -- or, without one, refuses the client
    // (tls_parse_ctos_psk(), following RFC 9846 Appendix F.6). With a
    // certificate the key is not needed until the cookie comes back. The
    // HelloRetryRequest commits to a cipher suite, so that is chosen for the
    // hash the client's binder says its key has.
    //
    // Falling back to the certificate also means choosing a signature
    // algorithm for it, which fails if the client offers none it can use --
    // as a client that wants only a pre-shared key need not. The endpoint
    // knows that from the failure and processes the ClientHello again with
    // psk_now set, asking the callback here after all, as for a server
    // without a certificate.
    bool retry = pending != nullptr && pending->psk_now;
    if (SSL_get_privatekey(ssl) != nullptr && !retry) {
      if (pending != nullptr) pending->psk_deferred = true;
      SteerSuites(ssl, OfferedBinderHashNid(ssl, identities[0]));
      return;
    }
    // Asked about the first identity alone: what a peer that has not shown
    // it holds its address can make the server run is one call per
    // ClientHello, not one per identity it lists.
    identities.resize(1);
  }

  // The answer given for the first ClientHello is reused for the second,
  // which repeats the client's random (RFC 8446 section 4.1.2), rather than
  // asking again: the callback then runs once per handshake, and the key
  // whose binder was checked in the first is the one checked in the second.
  const unsigned char* random = nullptr;
  bool have_random =
      SSL_client_hello_get0_random(ssl, &random) == SSL3_RANDOM_SIZE;

  for (std::string_view identity : identities) {
    if (previous.session && previous.from_callback && have_random &&
        previous.identity == identity &&
        memcmp(previous.client_random, random, SSL3_RANDOM_SIZE) == 0) {
      offer = GetPSKOffer(ssl, true);
      if (offer == nullptr) return;
      *offer = std::move(previous);
      SteerSuites(ssl,
                  SuiteHashNid(SSL_SESSION_get0_cipher(offer->session.get())));
      return;
    }

    bool threw = false;
    std::optional<PSKKey> key = ctx->LookupServerPSK(ssl, identity, &threw);
    // A throw declines, as it does under DTLS 1.2. A server with a
    // certificate can still go on without a key.
    if (threw) return;
    if (!key.has_value()) continue;

    InstallPSKOffer(ssl, identity, *key);
    offer = GetPSKOffer(ssl, false);
    if (offer != nullptr && offer->session && have_random) {
      offer->from_callback = true;
      memcpy(offer->client_random, random, SSL3_RANDOM_SIZE);
    }
    return;
  }
}

int DTLSContext::PSKFindSessionCallback(SSL* ssl,
                                        const unsigned char* identity,
                                        size_t identity_len,
                                        SSL_SESSION** session) {
  *session = nullptr;
  PSKOffer* offer = GetPSKOffer(ssl, false);
  if (offer != nullptr && offer->session &&
      offer->identity ==
          std::string_view(reinterpret_cast<const char*>(identity),
                           identity_len)) {
    // OpenSSL takes a reference and duplicates it.
    SSL_SESSION_up_ref(offer->session.get());
    *session = offer->session.get();
  }
  // No session is not an error: OpenSSL goes on to try the identity as a
  // resumption ticket.
  return 1;
}

int DTLSContext::PSKUseSessionCallback(SSL* ssl,
                                       const EVP_MD* md,
                                       const unsigned char** id,
                                       size_t* id_len,
                                       SSL_SESSION** session) {
  *session = nullptr;
  DTLSContext* ctx = FromSSL(ssl);
  if (ctx == nullptr) return 1;

  std::optional<ClientPSK> psk = ctx->LookupClientPSK(ssl, nullptr);
  if (!psk.has_value()) return 1;

  // |md| is set for the ClientHello answering a HelloRetryRequest, which
  // fixed the cipher suite and so the hash. A key bound to another hash
  // cannot be offered: OpenSSL fails the handshake as an application error
  // if it is (extensions_clnt.c). Offer nothing instead, as RFC 8446 section
  // 4.1.4 asks, and let the server decide whether it can go on without.
  if (md != nullptr && EVP_MD_get_type(md) != PSKHashNid(psk->key.hash)) {
    return 1;
  }

  SSL_SESSION* sess = NewPSKSession(ssl, psk->key);
  PSKOffer* offer = sess != nullptr ? GetPSKOffer(ssl, true) : nullptr;
  if (offer == nullptr) {
    SSL_SESSION_free(sess);
    return 0;
  }
  // OpenSSL copies the identity once this returns, so it is kept here.
  offer->identity = std::move(psk->identity);
  *id = reinterpret_cast<const unsigned char*>(offer->identity.data());
  *id_len = offer->identity.size();
  *session = sess;
  return 1;
}

DTLSContext* DTLSContext::FromSSL(SSL* ssl) {
  return static_cast<DTLSContext*>(SSL_get_ex_data(ssl, PSKContextIndex()));
}

bool DTLSContext::HasInstance(Environment* env, Local<Value> value) {
  return GetConstructorTemplate(env)->HasInstance(value);
}

Local<FunctionTemplate> DTLSContext::GetConstructorTemplate(Environment* env) {
  auto tmpl = env->dtls_context_constructor_template();
  if (tmpl.IsEmpty()) {
    Isolate* isolate = env->isolate();
    tmpl = NewFunctionTemplate(isolate, New);
    tmpl->SetClassName(FIXED_ONE_BYTE_STRING(isolate, "DTLSContext"));
    tmpl->InstanceTemplate()->SetInternalFieldCount(
        BaseObject::kInternalFieldCount);

    SetProtoMethod(isolate, tmpl, "setCert", SetCert);
    SetProtoMethod(isolate, tmpl, "setKey", SetKey);
    SetProtoMethod(isolate, tmpl, "addCACert", AddCACert);
    SetProtoMethod(isolate, tmpl, "setCiphers", SetCiphers);
    SetProtoMethod(isolate, tmpl, "setCipherSuites", SetCipherSuites);
    SetProtoMethod(isolate, tmpl, "setALPN", SetALPN);
    SetProtoMethod(isolate, tmpl, "setSRTP", SetSRTP);
    SetProtoMethod(isolate, tmpl, "setVerifyMode", SetVerifyMode);
    SetProtoMethod(isolate, tmpl, "loadDefaultCAs", LoadDefaultCAs);
    SetProtoMethod(isolate, tmpl, "setECDHCurve", SetECDHCurve);
    SetProtoMethod(isolate, tmpl, "setSessionIdContext", SetSessionIdContext);
    SetProtoMethod(isolate, tmpl, "setSNIContexts", SetSNIContexts);
    SetProtoMethod(isolate, tmpl, "setTicketKeys", SetTicketKeys);
    SetProtoMethod(isolate, tmpl, "setPSK", SetPSK);
    SetProtoMethod(isolate, tmpl, "setProtocolVersions", SetProtocolVersions);

    env->set_dtls_context_constructor_template(tmpl);
  }
  return tmpl;
}

void DTLSContext::InitPerContext(Local<Object> target,
                                 Local<Context> context,
                                 Environment* env) {
  SetConstructorFunction(context,
                         target,
                         "DTLSContext",
                         GetConstructorTemplate(env),
                         SetConstructorFunctionFlag::NONE);
}

void DTLSContext::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);
  registry->Register(SetCert);
  registry->Register(SetKey);
  registry->Register(AddCACert);
  registry->Register(SetCiphers);
  registry->Register(SetCipherSuites);
  registry->Register(SetALPN);
  registry->Register(SetSRTP);
  registry->Register(SetVerifyMode);
  registry->Register(LoadDefaultCAs);
  registry->Register(SetECDHCurve);
  registry->Register(SetSessionIdContext);
  registry->Register(SetSNIContexts);
  registry->Register(SetTicketKeys);
  registry->Register(SetPSK);
  registry->Register(SetProtocolVersions);
}

// new DTLSContext(isServer)
void DTLSContext::New(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK(args.IsConstructCall());

  bool is_server = args[0]->IsTrue();

  const SSL_METHOD* method;
  if (is_server) {
    method = DTLS_server_method();
  } else {
    method = DTLS_client_method();
  }

  ncrypto::SSLCtxPointer ctx(SSL_CTX_new(method));
  if (!ctx) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env,
                                             "Failed to create DTLS SSL_CTX");
  }

  // DTLS builds its SSL_CTX here instead of through SecureContext, so the
  // chain verification hook shared with TLS has to be installed explicitly.
  crypto::InstallCertVerifyCallback(ctx.get());

  // Default to DTLS 1.2 only. DTLS 1.0 (based on TLS 1.1) is deprecated
  // by RFC 8996 and lacks AEAD cipher suites.
  //
  // Checked because the whole point is to refuse DTLS 1.0. An OpenSSL built
  // without DTLS 1.2 would fail these and, unchecked, leave a context whose
  // floor is whatever the build allows -- the deprecated version this is
  // meant to exclude.
  if (SSL_CTX_set_min_proto_version(ctx.get(), DTLS1_2_VERSION) != 1 ||
      SSL_CTX_set_max_proto_version(ctx.get(), DTLS1_2_VERSION) != 1) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Failed to restrict the DTLS version to 1.2");
  }

  // Disable OpenSSL's MTU querying (we manage MTU manually).
  SSL_CTX_set_options(ctx.get(), SSL_OP_NO_QUERY_MTU);

  // Name the workarounds rather than taking SSL_OP_ALL. Its membership is not
  // stable -- it has held SSL_OP_LEGACY_SERVER_CONNECT in the past and does
  // not now -- so using the macro means silently inheriting whatever a future
  // OpenSSL decides belongs in it.
  //
  // All four of its current members are TLS-specific and inert under DTLS 1.2,
  // which is the only version this supports. They are kept so that behaviour
  // is unchanged from taking SSL_OP_ALL, not because any is known to be
  // needed:
  //
  //   DONT_INSERT_EMPTY_FRAGMENTS  the 1/n-1 split for CBC in TLS 1.0; DTLS
  //                                1.2 has explicit IVs and does not do it
  //   TLSEXT_PADDING               pads ClientHello for an F5 bug
  //   CRYPTOPRO_TLSEXT_BUG         GOST client workaround
  //   SAFARI_ECDHE_ECDSA_BUG       Safari on OS X 10.8
  SSL_CTX_set_options(ctx.get(),
                      SSL_OP_DONT_INSERT_EMPTY_FRAGMENTS |
                          SSL_OP_TLSEXT_PADDING | SSL_OP_CRYPTOPRO_TLSEXT_BUG |
                          SSL_OP_SAFARI_ECDHE_ECDSA_BUG);

  if (is_server) {
    // NOTE: SSL_OP_COOKIE_EXCHANGE must not be set here, on the context. It
    // would then be inherited by every SSL the context creates, including the
    // session SSLs built by CreateFromSSL() for peers that have *already*
    // completed the cookie exchange, which would leave them waiting for a
    // second one. DTLSv1_listen() sets the option on the individual SSL it is
    // given (d1_lib.c:804), and the endpoint sets it on each pending
    // handshake it creates, which is the correct scope.

    // Inert except on a pending handshake; see ClientHelloCallback(). Set on
    // every server context, not only the endpoint's, because the callback is
    // read through the SSL's current SSL_CTX and SNI may have switched it.
    SSL_CTX_set_client_hello_cb(ctx.get(), ClientHelloCallback, nullptr);

    // Enable session caching for session resumption.
    //
    // SSL_SESS_CACHE_NO_INTERNAL, matching node:tls and the client branch
    // below. The previous mode enabled OpenSSL's internal cache and then set
    // NO_AUTO_CLEAR, which is only coherent as node:tls uses it -- alongside
    // NO_INTERNAL, where there is no internal cache for the auto-clear to
    // walk. Enabled-plus-NO_AUTO_CLEAR instead meant every accepted session
    // was retained, with its master secret, for the 7200 second default
    // timeout and past it.
    SSL_CTX_set_session_cache_mode(
        ctx.get(), SSL_SESS_CACHE_SERVER | SSL_SESS_CACHE_NO_INTERNAL);

    // OpenSSL sends the first DTLS 1.3 session ticket and the session the
    // second, once the first is acknowledged; see
    // DTLSSession::SendSecondTicket().
    // TODO(@jasnell): Leave this at OpenSSL's default of two once OpenSSL no
    // longer acknowledges tickets it discards, and remove SendSecondTicket().
    SSL_CTX_set_num_tickets(ctx.get(), 1);
  } else {
    // Client session caching for resumption.
    SSL_CTX_set_session_cache_mode(
        ctx.get(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
    // Called because SSL_SESS_CACHE_CLIENT is set, NO_INTERNAL or not.
    SSL_CTX_sess_set_new_cb(ctx.get(), NewSessionCallback);
  }

  // NOTE: We do NOT call SSL_CTX_set_default_verify_paths() here.
  // CA loading is handled in JS: if the user provides custom CAs, only
  // those are loaded (via addCACert). Otherwise, system default CAs are
  // loaded via loadDefaultCAs(). This matches Node.js TLS behavior.

  new DTLSContext(env, args.This(), std::move(ctx), is_server);
}

void DTLSContext::SetCert(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (!args[0]->IsString()) {
    return THROW_ERR_INVALID_ARG_TYPE(env, "cert must be a string (PEM)");
  }

  Utf8Value cert_pem(env->isolate(), args[0]);

  auto bio = crypto::NodeBIO::NewFixed(*cert_pem, cert_pem.length());
  if (!bio) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to create BIO");
  }

  ncrypto::X509Pointer cert;
  ncrypto::X509Pointer issuer;
  if (crypto::SSL_CTX_use_certificate_chain(
          ctx->ctx_.get(), std::move(bio), &cert, &issuer) != 1) {
    return crypto::ThrowCryptoError(env, ERR_get_error(), "PEM_read_bio_X509");
  }
}

void DTLSContext::SetKey(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (!args[0]->IsString()) {
    return THROW_ERR_INVALID_ARG_TYPE(env, "key must be a string (PEM)");
  }

  Utf8Value key_pem(env->isolate(), args[0]);

  auto bio = crypto::NodeBIO::NewFixed(*key_pem, key_pem.length());
  if (!bio) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to create BIO");
  }

  // Optional passphrase for an encrypted key. Absent is not the same as
  // empty: UsePrivateKey() substitutes an empty ByteSource when given
  // nullptr, and OpenSSL reports a decryption failure either way.
  crypto::ByteSource passphrase;
  if (args[1]->IsString()) {
    passphrase = crypto::ByteSource::FromString(env, args[1].As<String>());
  }

  switch (crypto::UsePrivateKey(ctx->ctx_.get(), bio, &passphrase)) {
    case crypto::PrivateKeyResult::kSuccess:
      break;
    case crypto::PrivateKeyResult::kParseError:
      return crypto::ThrowCryptoError(
          env, ERR_get_error(), "PEM_read_bio_PrivateKey");
    case crypto::PrivateKeyResult::kApplyError:
      return crypto::ThrowCryptoError(
          env, ERR_get_error(), "SSL_CTX_use_PrivateKey");
  }

  // Verify that the private key matches the certificate.
  if (SSL_CTX_check_private_key(ctx->ctx_.get()) != 1) {
    return crypto::ThrowCryptoError(
        env, ERR_get_error(), "Private key does not match certificate");
  }
}

void DTLSContext::AddCACert(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (!args[0]->IsString()) {
    return THROW_ERR_INVALID_ARG_TYPE(env, "ca must be a string (PEM)");
  }

  Utf8Value ca_pem(env->isolate(), args[0]);

  auto bio = crypto::NodeBIO::NewFixed(*ca_pem, ca_pem.length());
  if (!bio) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to create BIO");
  }

  ncrypto::ClearErrorOnReturn clear_error_on_return;
  if (crypto::AddCACertificates(env, ctx->ctx_.get(), bio) == 0) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "No CA certificates found in PEM data");
  }
}

// setProtocolVersions(min, max), each DTLS1_2_VERSION or DTLS1_3_VERSION.
// JavaScript validates the names and their order; this only refuses values
// that are not one of the two versions this supports.
void DTLSContext::SetProtocolVersions(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  CHECK(args[0]->IsInt32());
  CHECK(args[1]->IsInt32());
  int min = args[0].As<Int32>()->Value();
  int max = args[1].As<Int32>()->Value();
  auto supported = [](int v) {
    return v == DTLS1_2_VERSION || v == DTLS1_3_VERSION;
  };
  CHECK(supported(min));
  CHECK(supported(max));

  // JavaScript refuses DTLS 1.3 first when it is not supported; see
  // IsDTLS13Supported().
  if (max == DTLS1_3_VERSION && !IsDTLS13Supported()) {
    return THROW_ERR_INVALID_STATE(env,
                                   "DTLS 1.3 requires OpenSSL 4.1.1 or later");
  }

  // Checked for the same reason the defaults are: a build that cannot do
  // the version asked for would otherwise leave the bound wherever it was.
  if (SSL_CTX_set_min_proto_version(ctx->ctx_.get(), min) != 1 ||
      SSL_CTX_set_max_proto_version(ctx->ctx_.get(), max) != 1) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Failed to set the DTLS protocol version range");
  }
}

void DTLSContext::SetCiphers(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (!args[0]->IsString()) {
    return THROW_ERR_INVALID_ARG_TYPE(env, "ciphers must be a string");
  }

  Utf8Value ciphers(env->isolate(), args[0]);
  if (SSL_CTX_set_cipher_list(ctx->ctx_.get(), *ciphers) != 1) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env,
                                             "SSL_CTX_set_cipher_list failed");
  }
}

// DTLS 1.3 cipher suites, which OpenSSL configures apart from the cipher list
// used by DTLS 1.2 and earlier: SSL_CTX_set_cipher_list() does not touch them.
void DTLSContext::SetCipherSuites(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  CHECK(args[0]->IsString());
  Utf8Value suites(env->isolate(), args[0]);
  if (SSL_CTX_set_ciphersuites(ctx->ctx_.get(), *suites) != 1) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env,
                                             "SSL_CTX_set_ciphersuites failed");
  }
}

void DTLSContext::SetALPN(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (!Buffer::HasInstance(args[0])) {
    return THROW_ERR_INVALID_ARG_TYPE(env, "alpnProtocols must be a Buffer");
  }

  const uint8_t* data = reinterpret_cast<const uint8_t*>(Buffer::Data(args[0]));
  size_t len = Buffer::Length(args[0]);

  if (ctx->is_server_) {
    // Server: store protocols for the selection callback.
    ctx->alpn_protos_.assign(data, data + len);
    SSL_CTX_set_alpn_select_cb(ctx->ctx_.get(), ALPNSelectCallback, ctx);
  } else {
    // Client: advertise protocols to the server. Returns 0 on success.
    if (SSL_CTX_set_alpn_protos(ctx->ctx_.get(), data, len) != 0) {
      return THROW_ERR_CRYPTO_OPERATION_FAILED(
          env, "SSL_CTX_set_alpn_protos failed");
    }
  }
}

void DTLSContext::SetSRTP(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (!args[0]->IsString()) {
    return THROW_ERR_INVALID_ARG_TYPE(env, "srtpProfiles must be a string");
  }

  Utf8Value profiles(env->isolate(), args[0]);
  if (SSL_CTX_set_tlsext_use_srtp(ctx->ctx_.get(), *profiles) != 0) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "SSL_CTX_set_tlsext_use_srtp failed");
  }
}

namespace {
// Installed only where the application has taken responsibility for the
// authorization decision itself: a server that asked for a client certificate
// but disabled rejection. Returning 1 unconditionally keeps the handshake
// going; the verification result is still recorded and remains reachable
// through SSL_get_verify_result(), which is what session.authorized reports.
//
// Everywhere else the callback is left null so OpenSSL enforces, and a peer
// that fails verification receives a proper alert.
int AllowUnauthorizedCallback(int preverify_ok, X509_STORE_CTX* ctx) {
  return 1;
}
}  // namespace

void DTLSContext::SetVerifyMode(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());

  CHECK(args[0]->IsInt32());
  CHECK(args[1]->IsBoolean());

  int mode = args[0].As<Int32>()->Value();
  bool defer_to_application = args[1]->IsTrue();

  SSL_CTX_set_verify(
      ctx->ctx_.get(),
      mode,
      defer_to_application ? AllowUnauthorizedCallback : nullptr);
}

void DTLSContext::LoadDefaultCAs(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());

  // This populates the verification store only, not the client-CA list sent
  // in a CertificateRequest. That is deliberate. The bundled root store holds
  // on the order of 150 certificates, and advertising all of their
  // distinguished names would produce a CertificateRequest of tens of
  // kilobytes -- which, over a datagram transport, then has to be fragmented
  // across many packets, any of which can be lost. node:tls does the same:
  // SSL_CTX_add_client_CA() is called for explicitly supplied chains and PFX
  // bundles, never from UseDefaultRootCertStore().
  crypto::UseDefaultRootCertStore(ctx->env(), ctx->ctx_.get());
}

// Scopes cached sessions to this server. OpenSSL refuses to resume a session
// whose id context differs from the one on the accepting SSL, which is what
// stops a session established under one configuration being resumed under
// another. It matters most when client certificates are in use.
void DTLSContext::SetSessionIdContext(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  CHECK(args[0]->IsString());
  Utf8Value sid_ctx(env->isolate(), args[0]);

  if (!SSL_CTX_set_session_id_context(
          ctx->ctx_.get(),
          reinterpret_cast<const unsigned char*>(*sid_ctx),
          sid_ctx.length())) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Failed to set session id context");
  }
}

// The wildcard key: the identity used when no host name matches.
constexpr const char* kSNIWildcard = "*";

// Ask JavaScript which identity to serve. Synchronous, like the PSK
// callbacks and for the same reason: suspending a DTLS handshake to await an
// answer would mean driving SSL_ERROR_WANT_X509_LOOKUP back through Cycle(),
// and a datagram peer is retransmitting while it waits.
DTLSContext* DTLSContext::SelectSNIContextFromCallback(SSL* ssl,
                                                       const char* servername) {
  HandleScope scope(env()->isolate());
  Context::Scope context_scope(env()->context());

  // Called rather than MakeCallback'd: this runs inside SSL_do_handshake(),
  // and MakeCallback drains the tick queue as its scope exits, which would
  // run user code in the middle of OpenSSL's state machine. See
  // LookupServerPSK().
  TryCatch try_catch(env()->isolate());

  // A client that sent no SNI extension still reaches here, and the callback
  // is told so rather than being given an empty string it cannot distinguish
  // from one.
  Local<Value> name = Undefined(env()->isolate());
  if (servername != nullptr) {
    Local<Value> name_str;
    if (!ToV8Value(env()->context(), servername).ToLocal(&name_str)) {
      ReportCallbackError(ssl, &try_catch);
      return nullptr;
    }
    // Reject a name that did not survive the round trip through UTF-8, so a
    // peer cannot offer bytes that reach JavaScript as replacement characters
    // and match a host it was never given.
    Utf8Value round_trip(env()->isolate(), name_str);
    if (round_trip != servername) return nullptr;
    name = name_str;
  }

  Local<Value> argv[] = {name};
  Local<Value> ret;
  if (!sni_callback_.Get(env()->isolate())
           ->Call(env()->context(), object(), 1, argv)
           .ToLocal(&ret)) {
    ReportCallbackError(ssl, &try_catch);
    return nullptr;
  }

  // Declining is not an error: it means this name is not served.
  if (!HasInstance(env(), ret)) return nullptr;

  DTLSContext* chosen;
  ASSIGN_OR_RETURN_UNWRAP(&chosen, ret.As<Object>(), nullptr);

  // Hold it. A context the callback built has no other owner once it
  // returns, and the handshake is not finished with it: SSL_set_SSL_CTX()
  // reassigns ssl->ctx, so a later callback resolving its configuration
  // through SSL_get_SSL_CTX() lands on this context and not on the one the
  // endpoint holds. Verified by pointer -- the PSK callback on a session
  // whose name was chosen here reports the chosen context, not the base.
  DTLSSession* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session != nullptr) session->SetSNIContext(chosen);

  return chosen;
}

int DTLSContext::SNISelectCallback(SSL* ssl, int* ad, void* arg) {
  auto* ctx = static_cast<DTLSContext*>(arg);

  const char* servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);

  auto it = servername != nullptr ? ctx->sni_contexts_.find(servername)
                                  : ctx->sni_contexts_.end();
  if (it == ctx->sni_contexts_.end()) {
    it = ctx->sni_contexts_.find(kSNIWildcard);
  }

  DTLSContext* chosen =
      it != ctx->sni_contexts_.end() ? it->second.get() : nullptr;

  // The map answers first, so a configuration using only the map still runs
  // no JavaScript inside the handshake. The callback is reached only when it
  // has nothing to say.
  if (chosen == nullptr && !ctx->sni_callback_.IsEmpty()) {
    // No JavaScript for a peer that has not completed the cookie exchange.
    // Carry on with the context already in place rather than refusing:
    // under DTLS 1.3 the first ClientHello is processed in full to produce
    // the HelloRetryRequest, and the callback runs for the second one.
    if (IsUnvalidatedPeer(ssl)) return SSL_TLSEXT_ERR_OK;
    chosen = ctx->SelectSNIContextFromCallback(ssl, servername);
  }

  if (chosen == nullptr) {
    // Configuring sni without a "*" entry, or a callback that declines, is a
    // statement that only the named hosts are served, so refuse anything
    // else rather than falling back to the endpoint's own certificate.
    *ad = SSL_AD_UNRECOGNIZED_NAME;
    return SSL_TLSEXT_ERR_ALERT_FATAL;
  }

  SSL_CTX* selected = chosen->ssl_ctx();
  if (SSL_set_SSL_CTX(ssl, selected) != selected) {
    *ad = SSL_AD_INTERNAL_ERROR;
    return SSL_TLSEXT_ERR_ALERT_FATAL;
  }

  // Nothing further is needed. node:tls follows SSL_set_SSL_CTX() with
  // SSL_set1_verify_cert_store() and a duplicated client-CA list, which
  // suggests the switch leaves verification behind; it does not.
  // SSL_set_SSL_CTX() reassigns ssl->ctx (ssl_lib.c), and both the
  // verification store and the client-CA list are read through it, so they
  // move with the certificate. Adding the calls anyway changed no observed
  // behaviour: an SNI identity trusting only ca2 rejects a ca1 client
  // either way.
  //
  // Verify mode is deliberately not touched. requestCert and
  // rejectUnauthorized belong to the endpoint rather than the identity and
  // are configured once on its own context.
  return SSL_TLSEXT_ERR_OK;
}

void DTLSContext::SetSNIContexts(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  CHECK(args[0]->IsArray());
  Local<Array> entries = args[0].As<Array>();

  // Built to one side and swapped in, so a failure part way through cannot
  // leave the context serving a half-populated map.
  std::unordered_map<std::string, BaseObjectWeakPtr<DTLSContext>> next;

  uint32_t length = entries->Length();
  for (uint32_t i = 0; i < length; i += 2) {
    Local<Value> host;
    Local<Value> value;
    if (!entries->Get(env->context(), i).ToLocal(&host) ||
        !entries->Get(env->context(), i + 1).ToLocal(&value)) {
      return;
    }

    CHECK(host->IsString());
    CHECK(DTLSContext::HasInstance(env, value));

    DTLSContext* entry;
    ASSIGN_OR_RETURN_UNWRAP(&entry, value.As<Object>());

    Utf8Value hostname(env->isolate(), host);
    next[*hostname] = BaseObjectWeakPtr<DTLSContext>(entry);
  }

  ctx->sni_contexts_ = std::move(next);

  // Assigned either way. Only ever setting it meant a context reconfigured
  // with a map and no callback kept the callback it was given before, which
  // for SNI is a fail-open: a map with no '*' entry is meant to refuse an
  // unmatched name, and a leftover callback answers it instead.
  if (args[1]->IsFunction()) {
    ctx->sni_callback_.Reset(env->isolate(), args[1].As<Function>());
  } else {
    ctx->sni_callback_.Reset();
  }

  if (ctx->sni_contexts_.empty() && ctx->sni_callback_.IsEmpty()) {
    SSL_CTX_set_tlsext_servername_callback(ctx->ctx_.get(), nullptr);
    SSL_CTX_set_tlsext_servername_arg(ctx->ctx_.get(), nullptr);
    return;
  }

  SSL_CTX_set_tlsext_servername_callback(ctx->ctx_.get(), SNISelectCallback);
  SSL_CTX_set_tlsext_servername_arg(ctx->ctx_.get(), ctx);
}

// Hand an exception thrown by one of the handshake callbacks to the session
// it belongs to, so it fails that handshake instead of reaching the process
// as an uncaughtException. The exception must not still be pending when
// control returns to OpenSSL, which goes on to build an alert and unwind
// through Cycle()'s error path.
void DTLSContext::ReportPSKError(SSL* ssl, std::string_view message) {
  DTLSContext* ctx = FromSSL(ssl);
  if (ctx == nullptr) return;

  Environment* env = ctx->env();
  HandleScope scope(env->isolate());
  Local<Value> str;
  if (!ToV8Value(env->context(), message).ToLocal(&str)) return;
  ReportHandshakeError(ssl, Exception::TypeError(str.As<String>()));
}

void DTLSContext::ReportHandshakeError(SSL* ssl, Local<Value> error) {
  DTLSSession* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session != nullptr) {
    session->SetPendingError(error);
    return;
  }
  // A DTLS 1.3 first ClientHello is processed before the peer's address has
  // been validated, by a pending handshake with no session behind it. Keep
  // the first error for the endpoint to report.
  PendingHandshakeState* pending = GetPendingState(ssl);
  DTLSContext* ctx = FromSSL(ssl);
  if (pending != nullptr && ctx != nullptr && pending->error.IsEmpty()) {
    pending->error.Reset(ctx->env()->isolate(), error);
  }
}

void DTLSContext::ReportCallbackError(SSL* ssl, TryCatch* try_catch) {
  if (!try_catch->HasCaught() || try_catch->HasTerminated()) return;

  Local<Value> exception = try_catch->Exception();

  // Clear before reporting: EmitCallback runs JavaScript, which cannot be
  // entered with an exception still pending.
  try_catch->Reset();

  if (exception.IsEmpty()) return;
  ReportHandshakeError(ssl, exception);
}

// The hash a key names, as JavaScript gave it. JavaScript validates the
// option forms; this is for what a callback returns.
static bool ParsePSKHash(Environment* env, Local<Value> value, PSKHash* out) {
  if (value->IsUndefined()) {
    *out = PSKHash::kSHA256;
    return true;
  }
  if (!value->IsString()) return false;
  Utf8Value name(env->isolate(), value);
  if (name == "sha256") {
    *out = PSKHash::kSHA256;
    return true;
  }
  if (name == "sha384") {
    *out = PSKHash::kSHA384;
    return true;
  }
  return false;
}

static PSKHash PSKHashFromOption(Environment* env, Local<Value> value) {
  PSKHash hash = PSKHash::kSHA256;
  CHECK(ParsePSKHash(env, value, &hash));
  return hash;
}

std::optional<PSKKey> DTLSContext::LookupServerPSK(SSL* ssl,
                                                   std::string_view identity,
                                                   bool* threw) {
  *threw = false;

  // The map first, so a configuration that uses only the map never runs
  // JavaScript inside the handshake.
  auto it = psk_identities_.find(std::string(identity));
  if (it != psk_identities_.end()) return it->second;

  if (psk_callback_.IsEmpty()) return std::nullopt;

  // Under DTLS 1.3 this is reached from ResolvePSKOffer(), which decides
  // whether a ClientHello from a peer that has not completed the cookie
  // exchange may run it at all; under DTLS 1.2 only once the exchange is
  // done, from the ClientKeyExchange.

  Environment* env = this->env();
  HandleScope scope(env->isolate());
  Context::Scope context_scope(env->context());

  // Called rather than MakeCallback'd, deliberately. MakeCallback drains the
  // tick queue as its scope exits, and this runs inside SSL_do_handshake():
  // measured, a nextTick scheduled by the callback runs before OpenSSL's
  // state machine has finished the transition it is in the middle of. The
  // module's other MakeCallback uses all fire at safe points in Cycle(),
  // after SSL_do_handshake() has returned. node:tls accepts that risk here;
  // this does not, having a reentrancy guard that exists because of it.
  //
  // The cost is that exceptions are ours to handle: a pending one would
  // otherwise be carried back into OpenSSL and surface as an
  // uncaughtException, killing the process over one bad callback.
  TryCatch try_catch(env->isolate());

  // An identity is opaque bytes on the wire. One with a NUL in it was
  // truncated at the NUL when OpenSSL passed it as a C string; it is refused
  // instead, so it cannot be mistaken for the shorter identity.
  if (identity.find('\0') != std::string_view::npos) return std::nullopt;

  Local<Value> identity_str;
  if (!ToV8Value(env->context(), identity).ToLocal(&identity_str)) {
    ReportCallbackError(ssl, &try_catch);
    *threw = true;
    return std::nullopt;
  }

  // Reject an identity that did not survive the round trip through UTF-8:
  // otherwise a peer could offer bytes that reach JavaScript as replacement
  // characters and match an identity it was never given. node:tls does the
  // same check.
  Utf8Value round_trip(env->isolate(), identity_str);
  if (round_trip.ToStringView() != identity) return std::nullopt;

  Local<Value> argv[] = {identity_str};
  Local<Value> ret;
  if (!psk_callback_.Get(env->isolate())
           ->Call(env->context(), object(), 1, argv)
           .ToLocal(&ret)) {
    ReportCallbackError(ssl, &try_catch);
    *threw = true;
    return std::nullopt;
  }

  PSKKey result;
  Local<Value> key_val = ret;
  if (!ret->IsArrayBufferView()) {
    // Anything that is not an object, such as undefined, refuses.
    if (!ret->IsObject()) return std::nullopt;
    // { key, hash }. Reading them can run a getter or a Proxy trap.
    Local<Object> obj = ret.As<Object>();
    Local<Value> hash_val;
    if (!obj->Get(env->context(), FIXED_ONE_BYTE_STRING(env->isolate(), "key"))
             .ToLocal(&key_val) ||
        !obj->Get(env->context(), FIXED_ONE_BYTE_STRING(env->isolate(), "hash"))
             .ToLocal(&hash_val)) {
      ReportCallbackError(ssl, &try_catch);
      *threw = true;
      return std::nullopt;
    }
    if (!key_val->IsArrayBufferView()) {
      ReportPSKError(ssl,
                     "The psk callback must return a TypedArray, a DataView, "
                     "or an object with a TypedArray or DataView 'key'");
      *threw = true;
      return std::nullopt;
    }
    if (!ParsePSKHash(env, hash_val, &result.hash)) {
      ReportPSKError(ssl,
                     "The psk callback's 'hash' must be 'sha256' or 'sha384'");
      *threw = true;
      return std::nullopt;
    }
  }

  ArrayBufferViewContents<unsigned char> key(key_val.As<ArrayBufferView>());
  // An empty key is "no key"; one too long for OpenSSL is refused as before.
  if (key.length() == 0 || key.length() > PSK_MAX_PSK_LEN) return std::nullopt;
  result.key.assign(key.data(), key.data() + key.length());
  return result;
}

unsigned int DTLSContext::PSKServerCallback(SSL* ssl,
                                            const char* identity,
                                            unsigned char* psk,
                                            unsigned int max_psk_len) {
  DTLSContext* ctx = FromSSL(ssl);
  if (ctx == nullptr || identity == nullptr) return 0;

  // Under DTLS 1.3 OpenSSL falls back to this callback for an identity
  // PSKFindSessionCallback() gave no session for. That identity has already
  // been looked up, by ResolvePSKOffer(); asking again would run JavaScript
  // twice for one ClientHello and bind the answer to SHA-256.
  if (SSL_get_state(ssl) == TLS_ST_SR_CLNT_HELLO) return 0;

  bool threw = false;
  std::optional<PSKKey> key = ctx->LookupServerPSK(ssl, identity, &threw);
  // The hash is DTLS 1.3's alone and is ignored here.
  if (!key.has_value() || key->key.size() > max_psk_len) return 0;

  memcpy(psk, key->key.data(), key->key.size());
  return static_cast<unsigned int>(key->key.size());
}

std::optional<ClientPSK> DTLSContext::LookupClientPSK(SSL* ssl,
                                                      const char* hint) {
  ClientPSK result{psk_client_identity_, psk_client_key_};

  if (!psk_callback_.IsEmpty()) {
    Environment* env = this->env();
    HandleScope scope(env->isolate());
    Context::Scope context_scope(env->context());
    // See LookupServerPSK for why this is Call() and not MakeCallback().
    TryCatch try_catch(env->isolate());

    // The hint is optional and frequently absent (RFC 4279 section 5.2).
    Local<Value> hint_value = Undefined(env->isolate());
    if (hint != nullptr) {
      if (!ToV8Value(env->context(), hint).ToLocal(&hint_value)) {
        ReportCallbackError(ssl, &try_catch);
        return std::nullopt;
      }
    }

    Local<Value> argv[] = {hint_value};
    Local<Value> ret;
    if (!psk_callback_.Get(env->isolate())
             ->Call(env->context(), object(), 1, argv)
             .ToLocal(&ret)) {
      ReportCallbackError(ssl, &try_catch);
      return std::nullopt;
    }
    if (!ret->IsObject()) {
      ReportPSKError(ssl, "The psk callback must return an object");
      return std::nullopt;
    }

    // Reading these can throw: the object is whatever the callback returned,
    // so a getter or a Proxy trap runs here. Report it rather than returning
    // with it caught but unreported, which loses the error the caller threw
    // and leaves it to unwind into OpenSSL when the TryCatch is destroyed.
    Local<Object> obj = ret.As<Object>();
    Local<Value> id_val;
    Local<Value> key_val;
    Local<Value> hash_val;
    if (!obj->Get(env->context(),
                  FIXED_ONE_BYTE_STRING(env->isolate(), "identity"))
             .ToLocal(&id_val) ||
        !obj->Get(env->context(), FIXED_ONE_BYTE_STRING(env->isolate(), "key"))
             .ToLocal(&key_val) ||
        !obj->Get(env->context(), FIXED_ONE_BYTE_STRING(env->isolate(), "hash"))
             .ToLocal(&hash_val)) {
      ReportCallbackError(ssl, &try_catch);
      return std::nullopt;
    }
    if (!id_val->IsString() || !key_val->IsArrayBufferView()) {
      ReportPSKError(ssl,
                     "The psk callback must return an object with a string "
                     "'identity' and a TypedArray or DataView 'key'");
      return std::nullopt;
    }
    if (!ParsePSKHash(env, hash_val, &result.key.hash)) {
      ReportPSKError(ssl,
                     "The psk callback's 'hash' must be 'sha256' or 'sha384'");
      return std::nullopt;
    }

    Utf8Value id(env->isolate(), id_val);
    ArrayBufferViewContents<unsigned char> key(key_val.As<ArrayBufferView>());
    result.identity.assign(*id, id.length());
    result.key.key.assign(key.data(), key.data() + key.length());
  }

  // Giving OpenSSL no key is how it is told there is no PSK, so each of
  // these would otherwise reach the caller as a handshake that failed for no
  // stated reason. An empty identity or key is the one case that really is
  // "no PSK". The limits are OpenSSL's, for either version: the identity is
  // written as a C string, so it needs room for the terminator.
  if (result.identity.empty() || result.key.key.empty()) return std::nullopt;
  if (result.identity.size() + 1 > PSK_MAX_IDENTITY_LEN) {
    ReportPSKError(ssl, "The psk identity is too long for this handshake");
    return std::nullopt;
  }
  if (result.key.key.size() > PSK_MAX_PSK_LEN) {
    ReportPSKError(ssl, "The psk key is too long for this handshake");
    return std::nullopt;
  }
  return result;
}

unsigned int DTLSContext::PSKClientCallback(SSL* ssl,
                                            const char* hint,
                                            char* identity,
                                            unsigned int max_identity_len,
                                            unsigned char* psk,
                                            unsigned int max_psk_len) {
  DTLSContext* ctx = FromSSL(ssl);
  if (ctx == nullptr) return 0;

  // A DTLS 1.3 ClientHello's key comes from PSKUseSessionCallback(). OpenSSL
  // falls back to this callback when that one offers none, which would run
  // JavaScript twice for one ClientHello and offer the key bound to SHA-256.
  if (SSL_get_state(ssl) == TLS_ST_CW_CLNT_HELLO) return 0;

  std::optional<ClientPSK> psk_value = ctx->LookupClientPSK(ssl, hint);
  if (!psk_value.has_value()) return 0;
  // The hash is DTLS 1.3's alone and is ignored here.
  const std::string& use_identity = psk_value->identity;
  const std::vector<unsigned char>& use_key = psk_value->key.key;

  if (use_identity.size() + 1 > max_identity_len) {
    ReportPSKError(ssl, "The psk identity is too long for this handshake");
    return 0;
  }
  if (use_key.size() > max_psk_len) {
    ReportPSKError(ssl, "The psk key is too long for this handshake");
    return 0;
  }

  memcpy(identity, use_identity.c_str(), use_identity.size() + 1);
  memcpy(psk, use_key.data(), use_key.size());
  return static_cast<unsigned int>(use_key.size());
}

void DTLSContext::SetTicketKeys(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());

  CHECK(args[0]->IsArrayBufferView());
  ArrayBufferViewContents<unsigned char> buf(args[0].As<ArrayBufferView>());

  // Key name, HMAC key and AES key concatenated. node:tls installs its own
  // callback and defines a 48-byte layout of its own; this uses OpenSSL's
  // native keys instead, which are longer -- a 32-byte HMAC key and AES-256
  // rather than 16 and AES-128 -- and need no callback. The length is asked
  // for rather than hardcoded, since it comes from a private OpenSSL header.
  long expected =  // NOLINT(runtime/int) -- SSL_CTX_ctrl returns long
      SSL_CTX_set_tlsext_ticket_keys(ctx->ctx_.get(), nullptr, 0);

  if (static_cast<long>(buf.length()) != expected) {  // NOLINT(runtime/int)
    return THROW_ERR_INVALID_ARG_VALUE(
        ctx->env(), "options.ticketKeys must be exactly %ld bytes", expected);
  }

  if (SSL_CTX_set_tlsext_ticket_keys(ctx->ctx_.get(),
                                     const_cast<unsigned char*>(buf.data()),
                                     buf.length()) != 1) {
    THROW_ERR_CRYPTO_OPERATION_FAILED(ctx->env(),
                                      "Failed to set session ticket keys");
  }
}

// setPSK(entries, hint, clientIdentity, clientKey, callback, clientHash)
//
// |entries| is a flattened [identity, key, hash, ...] array for a server; the
// client fields carry the single identity a client presents. A hash is
// 'sha256', 'sha384' or undefined, as validated by JavaScript. Any of them may
// be absent: a server may rely entirely on the callback, and a client may
// rely on it too.
void DTLSContext::SetPSK(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  if (args[0]->IsArray()) {
    Local<Array> entries = args[0].As<Array>();
    std::unordered_map<std::string, PSKKey> next;
    uint32_t length = entries->Length();
    for (uint32_t i = 0; i + 2 < length; i += 3) {
      Local<Value> identity;
      Local<Value> key;
      Local<Value> hash;
      if (!entries->Get(env->context(), i).ToLocal(&identity) ||
          !entries->Get(env->context(), i + 1).ToLocal(&key) ||
          !entries->Get(env->context(), i + 2).ToLocal(&hash)) {
        return;
      }
      CHECK(identity->IsString());
      CHECK(key->IsArrayBufferView());
      Utf8Value id(env->isolate(), identity);
      ArrayBufferViewContents<unsigned char> buf(key.As<ArrayBufferView>());
      next[std::string(*id, id.length())] = PSKKey{
          std::vector<unsigned char>(buf.data(), buf.data() + buf.length()),
          PSKHashFromOption(env, hash)};
    }
    ctx->psk_identities_ = std::move(next);
  }

  if (args[1]->IsString()) {
    Utf8Value hint(env->isolate(), args[1]);
    ctx->psk_identity_hint_.assign(*hint, hint.length());
  }

  if (args[2]->IsString()) {
    Utf8Value identity(env->isolate(), args[2]);
    ctx->psk_client_identity_.assign(*identity, identity.length());
  }

  if (args[3]->IsArrayBufferView()) {
    ArrayBufferViewContents<unsigned char> key(args[3].As<ArrayBufferView>());
    ctx->psk_client_key_.key.assign(key.data(), key.data() + key.length());
    ctx->psk_client_key_.hash = PSKHashFromOption(env, args[5]);
  }

  if (args[4]->IsFunction()) {
    ctx->psk_callback_.Reset(env->isolate(), args[4].As<Function>());
  } else {
    ctx->psk_callback_.Reset();
  }

  // Both pairs of callbacks: the legacy ones for DTLS 1.2, which has no
  // other, and the session ones for DTLS 1.3, which can carry a key's hash.
  // Each legacy callback stands aside when OpenSSL reaches it from a DTLS 1.3
  // ClientHello.
  if (ctx->is_server_) {
    SSL_CTX_set_psk_server_callback(ctx->ctx_.get(), PSKServerCallback);
    SSL_CTX_set_psk_find_session_callback(ctx->ctx_.get(),
                                          PSKFindSessionCallback);
    if (!ctx->psk_identity_hint_.empty() &&
        SSL_CTX_use_psk_identity_hint(ctx->ctx_.get(),
                                      ctx->psk_identity_hint_.c_str()) != 1) {
      THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to set PSK identity hint");
    }
  } else {
    SSL_CTX_set_psk_client_callback(ctx->ctx_.get(), PSKClientCallback);
    SSL_CTX_set_psk_use_session_callback(ctx->ctx_.get(),
                                         PSKUseSessionCallback);
  }
}

void DTLSContext::SetECDHCurve(const FunctionCallbackInfo<Value>& args) {
  DTLSContext* ctx;
  ASSIGN_OR_RETURN_UNWRAP(&ctx, args.This());
  Environment* env = ctx->env();

  CHECK(args[0]->IsString());
  Utf8Value curve(env->isolate(), args[0]);

  // "auto" means use OpenSSL's default curve selection.
  if (strcmp(*curve, "auto") != 0) {
    if (!SSL_CTX_set1_curves_list(ctx->ctx_.get(), *curve)) {
      return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to set ECDH curve");
    }
  }
}

// 1 byte family tag + 2 port + 16 address + 4 scope id.
constexpr size_t kMaxCanonicalAddrLen = 23;

// Writes the parts of an address that identify a peer -- family, port,
// address, and for IPv6 the scope id -- into `out`, returning the number of
// bytes written, or 0 for an address we do not understand.
//
// Deliberately not a memcpy of the sockaddr. That would fold in sin_zero and
// sin6_flowinfo: padding the kernel need not zero, and a QoS label that may
// differ between two datagrams from the same host. Either would change the
// cookie for an unchanged peer and fail the handshake. scope id is included
// because it does identify a link-local peer.
size_t CanonicalizeAddress(const sockaddr* sa, unsigned char* out) {
  switch (sa->sa_family) {
    case AF_INET: {
      const sockaddr_in* v4 = reinterpret_cast<const sockaddr_in*>(sa);
      out[0] = 4;
      memcpy(out + 1, &v4->sin_port, 2);
      memcpy(out + 3, &v4->sin_addr, 4);
      return 7;
    }
    case AF_INET6: {
      const sockaddr_in6* v6 = reinterpret_cast<const sockaddr_in6*>(sa);
      out[0] = 6;
      memcpy(out + 1, &v6->sin6_port, 2);
      memcpy(out + 3, &v6->sin6_addr, 16);
      memcpy(out + 19, &v6->sin6_scope_id, 4);
      return 23;
    }
    default:
      return 0;
  }
}

// HMAC-SHA256 cookie derived from the peer's address and a coarse time window
// so cookies expire (see kCookieWindowNs).
//
// The cookie is not bound to the ClientHello, which RFC 6347 section 4.2.1
// recommends, so within one window a cookie issued to an address is accepted
// for any handshake attempt from that address. The cookie's purpose --
// proving the peer can receive at the address it claims, so the handshake
// cannot be used to amplify traffic at a third party -- is unaffected by
// that. Binding it via SSL_get_client_random() was tried and does not work:
// the random is not populated consistently across the generate and verify
// callbacks during DTLSv1_listen(), and every handshake fails with a
// handshake_failure alert. Doing it would mean lifting the 32-byte random out
// of the raw ClientHello, which CouldBeClientHello() already walks, and
// stashing it next to current_cookie_peer_. During DTLSv1_listen() and
// while a handshake is pending the peer address comes from
// DTLSContext::current_cookie_peer_ (set synchronously before the call);
// during the session handshake it comes from the DTLSSession stored in SSL
// app_data.
//
// For DTLS 1.3 this is the application cookie OpenSSL embeds in, and
// authenticates as part of, the HelloRetryRequest cookie: with no stateless
// cookie callbacks installed it falls back to these.
bool DTLSContext::ComputeCookie(SSL* ssl,
                                uint64_t window,
                                unsigned char* out,
                                unsigned int* out_len) {
  // The context the SSL was created from, not SSL_get_SSL_CTX(): SNI can
  // switch the latter while the first ClientHello is processed, and the
  // cookie minted against one secret would then be checked against
  // another. An SSL from DTLSv1_listen() is never bound, and never switched.
  DTLSContext* dtls_ctx = FromSSL(ssl);
  if (dtls_ctx == nullptr) {
    dtls_ctx =
        static_cast<DTLSContext*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
  }
  CHECK_NOT_NULL(dtls_ctx);

  // Message = canonical peer address followed by the 8-byte window counter.
  unsigned char msg[kMaxCanonicalAddrLen + sizeof(uint64_t)];
  size_t addr_len = 0;

  void* app_data = SSL_get_app_data(ssl);
  if (app_data != nullptr) {
    // Session handshake path.
    const sockaddr* sa =
        static_cast<DTLSSession*>(app_data)->remote_address().data();
    addr_len = CanonicalizeAddress(sa, msg);
  } else {
    // DTLSv1_listen path -- use the peer address stored on the context.
    const sockaddr* sa = dtls_ctx->current_cookie_peer_.data();
    addr_len = CanonicalizeAddress(sa, msg);
  }

  // Fail closed rather than deriving a cookie from an address we could not
  // make sense of.
  if (addr_len == 0) return false;

  // Append the window counter in a fixed byte order.
  for (size_t i = 0; i < sizeof(uint64_t); i++) {
    msg[addr_len + i] = static_cast<unsigned char>((window >> (8 * i)) & 0xff);
  }

  unsigned char* result = HMAC(EVP_sha256(),
                               dtls_ctx->cookie_secret_.data(),
                               dtls_ctx->cookie_secret_.size(),
                               msg,
                               addr_len + sizeof(uint64_t),
                               out,
                               out_len);
  return result != nullptr;
}

int DTLSContext::CookieGenerateCallback(SSL* ssl,
                                        unsigned char* cookie,
                                        unsigned int* cookie_len) {
  const uint64_t window = uv_hrtime() / kCookieWindowNs;
  if (!ComputeCookie(ssl, window, cookie, cookie_len)) return 0;
  if (PendingHandshakeState* pending = GetPendingState(ssl)) {
    pending->cookie_sent = true;
  }
  return 1;
}

bool DTLSContext::CookieMatches(SSL* ssl,
                                const unsigned char* cookie,
                                size_t cookie_len) {
  const uint64_t window = uv_hrtime() / kCookieWindowNs;

  // Accept a cookie minted in the current window or the immediately preceding
  // one, so a handshake that straddles a window boundary still succeeds.
  unsigned char expected[EVP_MAX_MD_SIZE];
  unsigned int expected_len = 0;
  for (int i = 0; i < 2; i++) {
    if (i == 1 && window == 0) break;
    if (ComputeCookie(ssl, window - i, expected, &expected_len) &&
        cookie_len == expected_len &&
        CRYPTO_memcmp(cookie, expected, expected_len) == 0) {
      return true;
    }
  }
  return false;
}

bool DTLSContext::HelloCookieMatches(SSL* ssl) {
  const unsigned char* ext = nullptr;
  size_t len = 0;
  if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_cookie, &ext, &len) != 1 ||
      len < 2) {
    return false;
  }
  size_t cookie_len = (ext[0] << 8) | ext[1];
  if (cookie_len != len - 2) return false;
  const unsigned char* cookie = ext + 2;

  // OpenSSL's HelloRetryRequest cookie ends with the application cookie,
  // preceded by its one-byte length, and then an HMAC-SHA256 of everything
  // before it (tls_construct_stoc_cookie(), extensions_srvr.c). Only that
  // tail is read, so nothing depends on how OpenSSL lays out the state it
  // keeps in front of it. The application cookie is ComputeCookie()'s, which
  // binds the peer's address; OpenSSL's own HMAC is checked when it parses
  // the extension, after this callback.
  constexpr size_t kTrailer = SHA256_DIGEST_LENGTH;
  if (cookie_len < kTrailer + kCookieLen + 1) return false;
  const unsigned char* app = cookie + cookie_len - kTrailer - kCookieLen;
  if (app[-1] != kCookieLen) return false;
  return CookieMatches(ssl, app, kCookieLen);
}

int DTLSContext::CookieVerifyCallback(SSL* ssl,
                                      const unsigned char* cookie,
                                      unsigned int cookie_len) {
  if (!CookieMatches(ssl, cookie, cookie_len)) return 0;
  // The peer has shown it receives at the address it sends from. A session
  // promoted from a pending handshake waits on this before it is announced
  // to JavaScript.
  auto* session = static_cast<DTLSSession*>(SSL_get_app_data(ssl));
  if (session != nullptr) session->OnAddressValidated();
  return 1;
}

int DTLSContext::ALPNSelectCallback(SSL* ssl,
                                    const unsigned char** out,
                                    unsigned char* outlen,
                                    const unsigned char* in,
                                    unsigned int inlen,
                                    void* arg) {
  DTLSContext* ctx = static_cast<DTLSContext*>(arg);

  // This server does not do ALPN. Decline the extension and let the handshake
  // continue: the client offering protocols to a server that has none
  // configured is not an error. OpenSSL only calls this at all when the client
  // sent the extension, so a client that offered nothing never reaches here.
  if (ctx->alpn_protos_.empty()) {
    return SSL_TLSEXT_ERR_NOACK;
  }

  auto selected = crypto::SelectNextProtocol(
      {ctx->alpn_protos_.data(), ctx->alpn_protos_.size()}, {in, inlen});

  if (!selected.has_value()) {
    return SSL_TLSEXT_ERR_ALERT_FATAL;
  }

  crypto::SetSelectedProtocol(out, outlen, *selected);
  return SSL_TLSEXT_ERR_OK;
}

}  // namespace dtls
}  // namespace node

#endif  // HAVE_OPENSSL && HAVE_DTLS
