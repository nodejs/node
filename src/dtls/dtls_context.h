#pragma once

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#if HAVE_OPENSSL && HAVE_DTLS

#include <base_object.h>
#include <env.h>
#include <ncrypto.h>
#include <node_sockaddr.h>
#include <v8.h>

#include <openssl/dtls1.h>
#include <openssl/ssl.h>

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace node::dtls {

class DTLSSession;

// Whether the OpenSSL that Node.js is running against can be trusted with
// DTLS 1.3. OpenSSL 4.1.0 ends a server's handshake when an ACK arrives
// during it (openssl/openssl#33242), drops unacknowledged post-handshake
// messages when it reads a new one (openssl/openssl#32878), and moves to new
// sending keys before its KeyUpdate is acknowledged; 4.1.1 fixes all three,
// and node:dtls relies on its behaviour. Checked at run time, as a shared
// OpenSSL can be older than the headers Node.js was built with.
bool IsDTLS13Supported();

// Address validation progress for a server SSL that has not become a
// DTLSSession yet. See DTLSEndpoint::AcceptPendingHandshake().
struct PendingHandshakeState {
  // Set once the cookie flight (HelloVerifyRequest for DTLS 1.2,
  // HelloRetryRequest for DTLS 1.3) has been generated. The next
  // ClientHello is the one expected to carry the cookie back.
  bool cookie_sent = false;
  // An exception thrown by a callback while this handshake was being driven.
  // There is no session to report it to, so the endpoint reports it once
  // OpenSSL has returned.
  v8::Global<v8::Value> error;
  // The server's psk callback and an unvalidated first ClientHello; see
  // DTLSContext::ResolvePSKOffer(). psk_deferred is set when the callback
  // was not asked, leaving OpenSSL to answer with the certificate, so that
  // the endpoint knows a failure for want of one that the key would have
  // avoided can be retried. psk_now is set on the retry: the callback is
  // asked for this ClientHello after all.
  bool psk_deferred = false;
  bool psk_now = false;
};

// The hash a pre-shared key is bound to under DTLS 1.3. A TLS 1.3 PSK is
// used for exactly one hash (RFC 8446 section 4.2.11), and only with cipher
// suites using it. DTLS 1.2 binds keys to no hash and ignores this.
enum class PSKHash : uint8_t { kSHA256, kSHA384 };

struct PSKKey {
  std::vector<unsigned char> key;
  PSKHash hash = PSKHash::kSHA256;
};

// What a client's psk option or callback produced for one handshake.
struct ClientPSK {
  std::string identity;
  PSKKey key;
};

// DTLSContext wraps an SSL_CTX configured for DTLS.
// It manages certificate/key configuration, cipher selection,
// ALPN, and automatic cookie generation/verification for servers.
class DTLSContext final : public BaseObject {
 public:
  // Whether a value is a DTLSContext. ASSIGN_OR_RETURN_UNWRAP only DCHECKs
  // the internal field count, so in a release build it will happily
  // reinterpret some other BaseObject as this one.
  static bool HasInstance(Environment* env, v8::Local<v8::Value> value);

  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static void InitPerContext(v8::Local<v8::Object> target,
                             v8::Local<v8::Context> context,
                             Environment* env);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);

  DTLSContext(Environment* env,
              v8::Local<v8::Object> wrap,
              ncrypto::SSLCtxPointer ctx,
              bool is_server);

  SSL_CTX* ssl_ctx() const { return ctx_.get(); }
  bool has_psk_callback() const { return !psk_callback_.IsEmpty(); }

  // Record this context as the one an SSL was created from, so the callbacks
  // OpenSSL invokes without an argument of their own can find it again. Bound
  // to the SSL rather than the SSL_CTX because SNI reassigns the latter.
  void BindToSSL(SSL* ssl);

  // Mark |ssl| as a server handshake whose peer address has not been
  // validated yet, or clear the mark with nullptr. |state| is owned by the
  // caller and must outlive the mark.
  static void SetPendingState(SSL* ssl, PendingHandshakeState* state);
  static PendingHandshakeState* GetPendingState(SSL* ssl);

  // True if the DTLS 1.3 ClientHello being processed -- in the ClientHello
  // callback, or with the handshake suspended there -- carries, inside
  // OpenSSL's HelloRetryRequest cookie, an application cookie minted for
  // the peer. OpenSSL checks its own wrapper later, once it resumes.
  static bool HelloCookieMatches(SSL* ssl);

  // True if a handshake on this context may negotiate DTLS 1.3, which
  // validates the peer address with a HelloRetryRequest cookie rather than
  // the HelloVerifyRequest DTLSv1_listen() is limited to.
  bool AllowsDTLS13() const;

  // Set the peer address for cookie generation during DTLSv1_listen().
  void set_cookie_peer(const SocketAddress& addr) {
    current_cookie_peer_ = addr;
  }

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(DTLSContext)
  SET_SELF_SIZE(DTLSContext)

 private:
  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCert(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetKey(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void AddCACert(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCiphers(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCipherSuites(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetALPN(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSRTP(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetVerifyMode(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void LoadDefaultCAs(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetECDHCurve(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSessionIdContext(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSNIContexts(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetTicketKeys(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetPSK(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetProtocolVersions(
      const v8::FunctionCallbackInfo<v8::Value>& args);

  // Suspends a pending server handshake at the ClientHello that should carry
  // the cookie back, before OpenSSL verifies it, so the endpoint can turn the
  // bare SSL into a DTLSSession at a point where no OpenSSL call is in
  // progress. Everything after cookie verification -- SNI, PSK, key
  // derivation and the keylog lines it produces -- then runs against that
  // session. Also resolves a DTLS 1.3 ClientHello's pre-shared key; see
  // ResolvePSKOffer().
  static int ClientHelloCallback(SSL* ssl, int* al, void* arg);

  // True while |ssl| belongs to a peer that has not completed the cookie
  // exchange. The JavaScript SNI callback is not run for such a peer: its
  // source address may be forged. (Nor, mostly, is the PSK callback; see
  // ResolvePSKOffer().)
  static bool IsUnvalidatedPeer(SSL* ssl);

  // Client: OpenSSL has a new resumable session for the connection. Under
  // DTLS 1.2 that is at the end of the handshake; under DTLS 1.3 it is each
  // NewSessionTicket, which arrives after the handshake has completed.
  static int NewSessionCallback(SSL* ssl, SSL_SESSION* session);

  // RFC 4279 pre-shared keys. The identity map is consulted first and needs
  // no call into JavaScript; the callback, if there is one, is only reached
  // when the map does not answer. Both are synchronous -- OpenSSL wants the
  // key returned from the callback, and node:tls does the same.
  static unsigned int PSKServerCallback(SSL* ssl,
                                        const char* identity,
                                        unsigned char* psk,
                                        unsigned int max_psk_len);
  static unsigned int PSKClientCallback(SSL* ssl,
                                        const char* hint,
                                        char* identity,
                                        unsigned int max_identity_len,
                                        unsigned char* psk,
                                        unsigned int max_psk_len);

  // The DTLS 1.3 forms of the above. The legacy callbacks bind every key to
  // SHA-256; these hand OpenSSL an SSL_SESSION whose cipher names the hash.
  // The server's does not look anything up itself: the ClientHello callback
  // already has, before the cipher suite was chosen (see ResolvePSKOffer()).
  static int PSKFindSessionCallback(SSL* ssl,
                                    const unsigned char* identity,
                                    size_t identity_len,
                                    SSL_SESSION** session);
  static int PSKUseSessionCallback(SSL* ssl,
                                   const EVP_MD* md,
                                   const unsigned char** id,
                                   size_t* id_len,
                                   SSL_SESSION** session);

  // Server, DTLS 1.3: find the key for the first identity a ClientHello
  // offers, keep it for PSKFindSessionCallback(), and narrow the connection's
  // cipher suites to those using the key's hash. OpenSSL chooses the suite
  // before it looks at the pre_shared_key extension, and does not take the
  // key into account when it does. The identity map answers any ClientHello.
  // The callback is not asked for one whose sender has not shown it receives
  // at its address, unless OpenSSL cannot answer that ClientHello without
  // the key.
  static void ResolvePSKOffer(SSL* ssl);

  // Install |key| for |identity| as the ClientHello's pre-shared key.
  static void InstallPSKOffer(SSL* ssl,
                              std::string_view identity,
                              const PSKKey& key);

  // The server's key for |identity|: the map, then the callback. nullopt is
  // a refusal; |threw| is set if the callback threw or returned something
  // unusable, which has been reported.
  std::optional<PSKKey> LookupServerPSK(SSL* ssl,
                                        std::string_view identity,
                                        bool* threw);
  // The client's identity and key, from the option or the callback. nullopt
  // means none, any error having been reported.
  std::optional<ClientPSK> LookupClientPSK(SSL* ssl, const char* hint);

  static void ReportCallbackError(SSL* ssl, v8::TryCatch* try_catch);

  // Report a PSK callback that did not throw but gave back something
  // unusable. Returning 0 to OpenSSL is the "no PSK" signal, so without this
  // the caller's mistake arrives as a handshake failure naming no cause.
  static void ReportPSKError(SSL* ssl, std::string_view message);

  // Hand |error| to the session |ssl| belongs to or, for a server handshake
  // that has no session yet, keep it for the endpoint to report.
  static void ReportHandshakeError(SSL* ssl, v8::Local<v8::Value> error);

  DTLSContext* SelectSNIContextFromCallback(SSL* ssl, const char* servername);
  // Recover the context a callback without an argument slot belongs to.
  static DTLSContext* FromSSL(SSL* ssl);

  // Server Name Indication. Selection is a lookup in sni_contexts_ with no
  // call into JavaScript, so a handshake never has to be suspended and
  // re-entered the way node:tls does it.
  static int SNISelectCallback(SSL* ssl, int* ad, void* arg);

  // Compute the address-and-time-window-bound cookie for |window| into |out|
  // (which must have room for EVP_MAX_MD_SIZE bytes). Shared by the cookie
  // generate/verify callbacks.
  static bool ComputeCookie(SSL* ssl,
                            uint64_t window,
                            unsigned char* out,
                            unsigned int* out_len);

  // True if |cookie| is one CookieGenerateCallback() would have produced
  // for the peer of |ssl| in this time window or the last.
  static bool CookieMatches(SSL* ssl,
                            const unsigned char* cookie,
                            size_t cookie_len);

  // Automatic DTLS cookie callbacks
  static int CookieGenerateCallback(SSL* ssl,
                                    unsigned char* cookie,
                                    unsigned int* cookie_len);
  static int CookieVerifyCallback(SSL* ssl,
                                  const unsigned char* cookie,
                                  unsigned int cookie_len);

  // ALPN selection callback (server-side)
  static int ALPNSelectCallback(SSL* ssl,
                                const unsigned char** out,
                                unsigned char* outlen,
                                const unsigned char* in,
                                unsigned int inlen,
                                void* arg);

  ncrypto::SSLCtxPointer ctx_;
  bool is_server_;

  // Secret key for HMAC-based cookie generation
  std::vector<uint8_t> cookie_secret_;

  // Peer address for current DTLSv1_listen cookie exchange.
  // Set synchronously before DTLSv1_listen() and consumed by the
  // cookie generate/verify callbacks during that call.
  //
  // Value-initialised: SocketAddress's default constructor is `= default`,
  // which leaves its sockaddr_storage holding whatever was on the heap. Every
  // path sets this before the callbacks run, so reading it uninitialised is
  // not reachable today, but a zeroed family makes CanonicalizeAddress fail
  // closed instead of deriving a cookie from stale bytes.
  SocketAddress current_cookie_peer_{};

  // ALPN protocols (server-side selection list)
  std::vector<uint8_t> alpn_protos_;

  // Host name -> context, for SNI. Empty unless the application supplied an
  // sni map. The "*" key, if present, is the fallback for names that do not
  // match; without it an unmatched name is refused.
  // Weak: a context may appear in its own map, or in a cycle with another,
  // and a strong count would never reach zero. The JavaScript wrapper holds
  // these so the collector can trace and break such a cycle.
  std::unordered_map<std::string, BaseObjectWeakPtr<DTLSContext>> sni_contexts_;

  // PSK identity -> key (server), and the single identity a client presents.
  std::unordered_map<std::string, PSKKey> psk_identities_;
  std::string psk_identity_hint_;
  std::string psk_client_identity_;
  PSKKey psk_client_key_;

  // Consulted only when the map does not answer.
  v8::Global<v8::Function> psk_callback_;
  v8::Global<v8::Function> sni_callback_;
};

}  // namespace node::dtls

#endif  // HAVE_OPENSSL && HAVE_DTLS
#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
