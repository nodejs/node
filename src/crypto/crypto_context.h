#ifndef SRC_CRYPTO_CRYPTO_CONTEXT_H_
#define SRC_CRYPTO_CRYPTO_CONTEXT_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "base_object.h"
#include "crypto/crypto_keys.h"
#include "crypto/crypto_util.h"
#include "env.h"
#include "memory_tracker.h"
#include "v8.h"

#ifdef NODE_OPENSSL_HAS_CERT_COMP
#include <vector>
#endif

namespace node {
namespace crypto {
// A maxVersion of 0 means "any", but OpenSSL may support TLS versions that
// Node.js doesn't, so pin the max to what we do support.
constexpr int kMaxSupportedVersion = TLS1_3_VERSION;

void GetRootCertificates(
    const v8::FunctionCallbackInfo<v8::Value>& args);

X509_STORE* NewRootCertStore(Environment* env);

X509_STORE* GetOrCreateRootCertStore(Environment* env);

// Installs the certificate verification callback that applies the SPKI
// blocklist (and, on OpenSSL 4.1+, the CN name-constraint handling) to every
// chain verified through `ctx`. Must be called for every SSL_CTX Node.js
// creates, since SSL_CTX_set_cert_verify_callback replaces any earlier hook.
void InstallCertVerifyCallback(SSL_CTX* ctx);

ncrypto::BIOPointer LoadBIO(Environment* env, v8::Local<v8::Value> v);

class SecureContext final : public BaseObject {
 public:
  using GetSessionCb = SSL_SESSION* (*)(SSL*, const unsigned char*, int, int*);
  using KeylogCb = void (*)(const SSL*, const char*);
  using NewSessionCb = int (*)(SSL*, SSL_SESSION*);
  using SelectSNIContextCb = int (*)(SSL*, int*, void*);
#ifdef OPENSSL_IS_BORINGSSL
  using ClientHelloCb = ssl_select_cert_result_t (*)(const SSL_CLIENT_HELLO*);
#else
  using ClientHelloCb = int (*)(SSL*, int*, void*);
#endif

  ~SecureContext() override;

  static bool HasInstance(Environment* env, const v8::Local<v8::Value>& value);
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static void Initialize(Environment* env, v8::Local<v8::Object> target);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);
  static SecureContext* Create(Environment* env);

  const ncrypto::SSLCtxPointer& ctx() const { return ctx_; }
  // True if CA certificates were added with addCACert(), as opposed to the
  // context relying on the default root store.
  bool has_own_ca() const { return has_own_ca_; }
  // True if a CRL was added with addCRL().
  bool has_own_crl() const {
    return has_own_crl_;
  }
  const std::string& session_id_context() const {
    return session_id_context_;
  }

  // Non-const ctx() that allows for non-default initialization of
  // the SecureContext.
  ncrypto::SSLCtxPointer& ctx() { return ctx_; }

#ifdef NODE_OPENSSL_HAS_CERT_COMP
  bool HasCertCompression() const {
    return cert_comp_prefs_len_ > 0;
  }
  int* CertCompPrefs() {
    return cert_comp_prefs_;
  }
  size_t CertCompPrefsLen() const {
    return cert_comp_prefs_len_;
  }

  struct CompressedCertData {
    int algorithm;
    std::vector<unsigned char> data;
    size_t orig_length;
  };
  const std::vector<CompressedCertData>& CompressedCerts() const {
    return compressed_certs_;
  }
#endif

  ncrypto::SSLPointer CreateSSL();

  void SetClientHelloCallback(ClientHelloCb cb);
  void SetGetSessionCallback(GetSessionCb cb);
  void SetKeylogCallback(KeylogCb cb);
  void SetNewSessionCallback(NewSessionCb cb);
  void SetSelectSNIContextCallback(SelectSNIContextCb cb);

  inline const ncrypto::X509Pointer& issuer() const { return issuer_; }
  inline const ncrypto::X509Pointer& cert() const { return cert_; }

  v8::Maybe<void> AddCert(Environment* env, ncrypto::BIOPointer&& bio);
  v8::Maybe<void> SetCRL(Environment* env, const ncrypto::BIOPointer& bio);
  v8::Maybe<void> UseKey(Environment* env, const KeyObjectData& key);

  void SetCACert(const ncrypto::BIOPointer& bio);
  void SetRootCerts();

  void SetX509StoreFlag(unsigned long flags);  // NOLINT(runtime/int)
  X509_STORE* GetCertStoreOwnedByThisSecureContext();

#ifdef OPENSSL_IS_BORINGSSL
  bool AddVerifyCRLs(SSL* ssl) const;
  static void ClearVerifyCRLs(SSL* ssl);
#elif NCRYPTO_USE_OPENSSL3_PROVIDER || NCRYPTO_USE_LEGACY_OPENSSL
  // Returns a trust store made of the certificates and CRLs of `source`, the
  // trust store of `trust`, and the CRLs of this context. The store is cached
  // until `source`, `trust` or this context change. Returns nullptr on
  // failure.
  X509_STORE* GetStoreWithCRLs(X509_STORE* source, const SecureContext* trust);
#else
#error "Unsupported crypto backend"
#endif

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(SecureContext)
  SET_SELF_SIZE(SecureContext)

  static const int kMaxSessionSize = 10 * 1024;

  // See TicketKeyCallback
  static const int kTicketKeyReturnIndex = 0;
  static const int kTicketKeyHMACIndex = 1;
  static const int kTicketKeyAESIndex = 2;
  static const int kTicketKeyNameIndex = 3;
  static const int kTicketKeyIVIndex = 4;

 protected:
  // OpenSSL structures are opaque. This is sizeof(SSL_CTX) for OpenSSL 1.1.1b:
  static const int64_t kExternalSize = 1024;

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Init(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetKey(const v8::FunctionCallbackInfo<v8::Value>& args);
#ifndef OPENSSL_NO_ENGINE
  static void SetEngineKey(const v8::FunctionCallbackInfo<v8::Value>& args);
#endif  // !OPENSSL_NO_ENGINE
  static void SetCert(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void AddCACert(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void UseOwnCA(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetAllowPartialTrustChain(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void AddCRL(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void AddRootCerts(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCipherSuites(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCiphers(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSigalgs(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetECDHCurve(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetDHParam(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetOptions(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSessionIdContext(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetSessionTimeout(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetCertificateCompression(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetCertificateCompressionAlgorithms(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetMinProto(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetMaxProto(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetMinProto(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetMaxProto(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Close(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void LoadPKCS12(const v8::FunctionCallbackInfo<v8::Value>& args);
#ifndef OPENSSL_NO_ENGINE
  static void SetClientCertEngine(
      const v8::FunctionCallbackInfo<v8::Value>& args);
#endif  // !OPENSSL_NO_ENGINE
  static void GetTicketKeys(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetTicketKeys(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void EnableTicketKeyCallback(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void CtxGetter(const v8::FunctionCallbackInfo<v8::Value>& info);

  template <bool primary>
  static void GetCertificate(const v8::FunctionCallbackInfo<v8::Value>& args);

  // Test-only hooks for the SPKI blocklist that every SSL_CTX applies
  // during certificate verification. Reachable through
  // internalBinding('crypto') with --expose-internals. The argument is the
  // SHA-256 of a DER-encoded SubjectPublicKeyInfo.
  static void AddBlockedSPKIForTesting(
      const v8::FunctionCallbackInfo<v8::Value>& args);
  static void ClearBlockedSPKIsForTesting(
      const v8::FunctionCallbackInfo<v8::Value>& args);

  static int TicketKeyCallback(SSL* ssl,
                               unsigned char* name,
                               unsigned char* iv,
                               EVP_CIPHER_CTX* ectx,
#if NCRYPTO_USE_OPENSSL3_PROVIDER
                               EVP_MAC_CTX* hctx,
#else
                               HMAC_CTX* hctx,
#endif
                               int enc);

  static int TicketCompatibilityCallback(SSL* ssl,
                                         unsigned char* name,
                                         unsigned char* iv,
                                         EVP_CIPHER_CTX* ectx,
#if NCRYPTO_USE_OPENSSL3_PROVIDER
                                         EVP_MAC_CTX* hctx,
#else
                                         HMAC_CTX* hctx,
#endif
                                         int enc);

  SecureContext(Environment* env, v8::Local<v8::Object> wrap);
  void Reset();

 private:
  ncrypto::SSLCtxPointer ctx_;
  ncrypto::X509Pointer cert_;
  ncrypto::X509Pointer issuer_;
  // Non-owning cache for SSL_CTX_get_cert_store(ctx_.get())
  X509_STORE* own_cert_store_cache_ = nullptr;
  std::string session_id_context_;
#ifndef OPENSSL_NO_ENGINE
  bool client_cert_engine_provided_ = false;
  ncrypto::EnginePointer private_key_engine_;
#endif  // !OPENSSL_NO_ENGINE
  bool has_own_ca_ = false;
  bool has_own_crl_ = false;
#ifdef OPENSSL_IS_BORINGSSL
  // BoringSSL stores do not expose CRLs for enumeration.
  bssl::UniquePtr<STACK_OF(X509_CRL)> own_crls_;
#elif NCRYPTO_USE_OPENSSL3_PROVIDER || NCRYPTO_USE_LEGACY_OPENSSL
  uint64_t cert_store_generation_ = 0;
  // Cache for GetStoreWithCRLs(). `crl_store_source_` holds a reference so
  // that its address cannot be reused while it is part of the cache key.
  ncrypto::DeleteFnPtr<X509_STORE, X509_STORE_free> crl_store_;
  ncrypto::DeleteFnPtr<X509_STORE, X509_STORE_free> crl_store_source_;
  uint64_t crl_store_source_generation_ = 0;
  uint64_t crl_store_generation_ = 0;
#else
#error "Unsupported crypto backend"
#endif

  unsigned char ticket_key_name_[16];
  unsigned char ticket_key_aes_[16];
  unsigned char ticket_key_hmac_[16];

#ifdef NODE_OPENSSL_HAS_CERT_COMP
  int cert_comp_prefs_[TLSEXT_comp_cert_limit] = {};
  size_t cert_comp_prefs_len_ = 0;
  std::vector<CompressedCertData> compressed_certs_;
#endif
};

int SSL_CTX_use_certificate_chain(SSL_CTX* ctx,
                                  ncrypto::BIOPointer&& in,
                                  ncrypto::X509Pointer* cert,
                                  ncrypto::X509Pointer* issuer);

}  // namespace crypto
}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
#endif  // SRC_CRYPTO_CRYPTO_CONTEXT_H_
