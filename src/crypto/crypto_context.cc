#include "crypto/crypto_context.h"
#include "base_object-inl.h"
#include "crypto/crypto_bio.h"
#include "crypto/crypto_common.h"
#include "crypto/crypto_pkcs12.h"
#include "crypto/crypto_tls_certificates.h"
#include "crypto/crypto_util.h"
#include "env-inl.h"
#include "memory_tracker-inl.h"
#include "ncrypto.h"
#include "node.h"
#include "node_buffer.h"
#include "node_options.h"
#include "util.h"
#include "v8.h"

#ifdef NODE_OPENSSL_HAS_CERT_COMP
#include <openssl/comp.h>
#endif
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#ifdef __APPLE__
#include <Security/Security.h>
#endif

#ifdef _WIN32
#include <Windows.h>
#include <wincrypt.h>
#endif

#include <array>
#include <memory>
#include <set>

namespace node {

using ncrypto::BIOPointer;
using ncrypto::Cipher;
using ncrypto::ClearErrorOnReturn;
using ncrypto::DHPointer;
using ncrypto::Digest;
using ncrypto::EVPKeyPointer;
using ncrypto::KeyAlgorithm;
using ncrypto::MarkPopErrorOnReturn;
using ncrypto::SSLPointer;
using ncrypto::StackOfX509;
using ncrypto::X509Pointer;
using ncrypto::X509View;
using v8::Array;
using v8::ArrayBufferView;
using v8::Boolean;
using v8::Context;
using v8::DontDelete;
using v8::EscapableHandleScope;
using v8::Exception;
using v8::External;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Int32;
using v8::Integer;
using v8::Isolate;
using v8::JustVoid;
using v8::Local;
using v8::LocalVector;
using v8::Maybe;
using v8::MaybeLocal;
using v8::Nothing;
using v8::Object;
using v8::PropertyAttribute;
using v8::ReadOnly;
using v8::Signature;
using v8::String;
using v8::Value;

namespace crypto {
static const char* const root_certs[] = {
#include "node_root_certs.h"  // NOLINT(build/include_order)
};

static std::string extra_root_certs_file;  // NOLINT(runtime/string)

static std::atomic<bool> has_cached_bundled_root_certs{false};
static std::atomic<bool> has_cached_system_root_certs{false};
static std::atomic<bool> has_cached_extra_root_certs{false};
#ifndef OPENSSL_IS_BORINGSSL
// Source of SecureContext::cert_store_generation_. Global so that the
// generations of different contexts never collide.
static std::atomic<uint64_t> next_cert_store_generation{0};
#endif

// Used for sets of X509.
struct X509Less {
  bool operator()(const ncrypto::X509Pointer& lhs,
                  const ncrypto::X509Pointer& rhs) const noexcept {
    return X509_cmp(lhs.get(), rhs.get()) < 0;
  }
};
using X509Set = std::set<ncrypto::X509Pointer, X509Less>;

struct RootCertStore {
  // See NewRootCertStore() on what it contains.
  DeleteFnPtr<X509_STORE, X509_STORE_free> store;
  // Set by tls.setDefaultCACertificates(). Once set, NewRootCertStore()
  // copies these certificates instead of loading the defaults.
  std::unique_ptr<X509Set> certs_from_users;
};

void FreeRootCertStore(RootCertStore* root_certs) {
  delete root_certs;
}

static RootCertStore* GetRootCertStore(Environment* env) {
  if (!env->root_cert_store) env->root_cert_store.reset(new RootCertStore());
  return env->root_cert_store.get();
}

X509_STORE* GetOrCreateRootCertStore(Environment* env) {
  RootCertStore* root_certs = GetRootCertStore(env);
  if (!root_certs->store) root_certs->store.reset(NewRootCertStore(env));
  return root_certs->store.get();
}

#ifndef OPENSSL_IS_BORINGSSL
// Whether NewRootCertStore() makes the store look certificates up in the
// default OpenSSL locations, as with --use-openssl-ca.
static bool RootCertStoreUsesDefaultPaths(Environment* env) {
  if (GetRootCertStore(env)->certs_from_users) return false;
  Mutex::ScopedLock cli_lock(node::per_process::cli_options_mutex);
  return per_process::cli_options->ssl_openssl_cert_store;
}
#endif

// Takes a string or buffer and loads it into a BIO.
// Caller responsible for BIO_free_all-ing the returned object.
BIOPointer LoadBIO(Environment* env, Local<Value> v) {
  if (v->IsString() || v->IsArrayBufferView()) {
    auto bio = BIOPointer::NewSecMem();
    if (!bio) return {};
    ByteSource bsrc = ByteSource::FromStringOrBuffer(env, v);
    if (bsrc.size() > INT_MAX) return {};
    int written = BIOPointer::Write(
        &bio, std::string_view(bsrc.data<char>(), bsrc.size()));
    if (written < 0) return {};
    if (static_cast<size_t>(written) != bsrc.size()) return {};
    return bio;
  }
  return {};
}

namespace {
int SSL_CTX_use_certificate_chain(SSL_CTX* ctx,
                                  X509Pointer&& x,
                                  STACK_OF(X509)* extra_certs,
                                  X509Pointer* cert,
                                  X509Pointer* issuer_) {
  CHECK(!*issuer_);
  CHECK(!*cert);
  X509* issuer = nullptr;

  int ret = SSL_CTX_use_certificate(ctx, x.get());

  if (ret) {
    // If we could set up our certificate, now proceed to
    // the CA certificates.
    SSL_CTX_clear_extra_chain_certs(ctx);

    for (OPENSSL_SIZE_T i = 0; i < sk_X509_num(extra_certs); i++) {
      X509* ca = sk_X509_value(extra_certs, i);

      // NOTE: Increments reference count on `ca`
      if (!SSL_CTX_add1_chain_cert(ctx, ca)) {
        ret = 0;
        issuer = nullptr;
        break;
      }
      // Note that we must not free r if it was successfully
      // added to the chain (while we must free the main
      // certificate, since its reference count is increased
      // by SSL_CTX_use_certificate).

      // Find issuer
      if (issuer != nullptr || X509_check_issued(ca, x.get()) != X509_V_OK)
        continue;

      issuer = ca;
    }
  }

  // Try getting issuer from a cert store
  if (ret) {
    if (issuer == nullptr) {
      // TODO(tniessen): SSL_CTX_get_issuer does not allow the caller to
      // distinguish between a failed operation and an empty result. Fix that
      // and then handle the potential error properly here (set ret to 0).
      *issuer_ = X509Pointer::IssuerFrom(ctx, x.view());
      // NOTE: get_cert_store doesn't increment reference count,
      // no need to free `store`
    } else {
      // Increment issuer reference count
      issuer_->reset(X509_dup(issuer));
      if (!*issuer_) {
        ret = 0;
      }
    }
  }

  if (ret && x != nullptr) {
    cert->reset(X509_dup(x.get()));
    if (!*cert)
      ret = 0;
  }
  return ret;
}

}  // namespace

// Read a file that contains our certificate in "PEM" format,
// possibly followed by a sequence of CA certificates that should be
// sent to the peer in the Certificate message.
//
// Taken from OpenSSL - edited for style.
int SSL_CTX_use_certificate_chain(SSL_CTX* ctx,
                                  BIOPointer&& in,
                                  X509Pointer* cert,
                                  X509Pointer* issuer) {
  // Just to ensure that `ERR_peek_last_error` below will return only errors
  // that we are interested in
  ERR_clear_error();

  X509Pointer x(
      PEM_read_bio_X509_AUX(in.get(), nullptr, NoPasswordCallback, nullptr));

  if (!x)
    return 0;

  unsigned long err = 0;  // NOLINT(runtime/int)

  StackOfX509 extra_certs(sk_X509_new_null());
  if (!extra_certs)
    return 0;

  while (X509Pointer extra {PEM_read_bio_X509(in.get(),
                                    nullptr,
                                    NoPasswordCallback,
                                    nullptr)}) {
    if (sk_X509_push(extra_certs.get(), extra.get())) {
      extra.release();
      continue;
    }

    return 0;
  }

  // When the while loop ends, it's usually just EOF.
  err = ERR_peek_last_error();
  if (ERR_GET_LIB(err) == ERR_LIB_PEM &&
      ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
    ERR_clear_error();
  } else {
    // some real error
    return 0;
  }

  return SSL_CTX_use_certificate_chain(ctx,
                                       std::move(x),
                                       extra_certs.get(),
                                       cert,
                                       issuer);
}

static unsigned long LoadCertsFromBIO(  // NOLINT(runtime/int)
    std::vector<ncrypto::X509Pointer>* certs,
    BIOPointer bio) {
  MarkPopErrorOnReturn mark_pop_error_on_return;

  while (X509* x509 = PEM_read_bio_X509(
             bio.get(), nullptr, NoPasswordCallback, nullptr)) {
    certs->emplace_back(x509);
  }

  unsigned long err = ERR_peek_last_error();  // NOLINT(runtime/int)
  // Ignore error if its EOF/no start line found.
  if (ERR_GET_LIB(err) == ERR_LIB_PEM &&
      ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
    return 0;
  } else {
    return err;
  }
}

static unsigned long LoadCertsFromFile(  // NOLINT(runtime/int)
    std::vector<ncrypto::X509Pointer>* certs,
    const char* file) {
  MarkPopErrorOnReturn mark_pop_error_on_return;

  auto bio = BIOPointer::NewFile(file, "r");
  if (!bio) return ERR_get_error();

  return LoadCertsFromBIO(certs, std::move(bio));
}

// Indicates the trust status of a certificate.
enum class TrustStatus {
  // Trust status is unknown / uninitialized.
  UNKNOWN,
  // Certificate inherits trust value from its issuer. If the certificate is the
  // root of the chain, this implies distrust.
  UNSPECIFIED,
  // Certificate is a trust anchor.
  TRUSTED,
  // Certificate is blocked / explicitly distrusted.
  DISTRUSTED
};

bool isSelfIssued(X509* cert) {
  auto subject = X509_get_subject_name(cert);
  auto issuer = X509_get_issuer_name(cert);

  return X509_NAME_cmp(subject, issuer) == 0;
}

// The following code is loosely based on
// https://github.com/chromium/chromium/blob/54bd8e3/net/cert/internal/trust_store_mac.cc
// and
// https://github.com/chromium/chromium/blob/0192587/net/cert/internal/trust_store_win.cc
// Copyright 2015 The Chromium Authors
// Licensed under a BSD-style license
// See https://chromium.googlesource.com/chromium/src/+/HEAD/LICENSE for
// details.
#ifdef __APPLE__
TrustStatus IsTrustDictionaryTrustedForPolicy(CFDictionaryRef trust_dict,
                                              bool is_self_issued) {
  // Trust settings may be scoped to a single application
  // skip as this is not supported
  if (CFDictionaryContainsKey(trust_dict, kSecTrustSettingsApplication)) {
    return TrustStatus::UNSPECIFIED;
  }

  // Trust settings may be scoped using policy-specific constraints. For
  // example, SSL trust settings might be scoped to a single hostname, or EAP
  // settings specific to a particular WiFi network.
  // As this is not presently supported, skip any policy-specific trust
  // settings.
  if (CFDictionaryContainsKey(trust_dict, kSecTrustSettingsPolicyString)) {
    return TrustStatus::UNSPECIFIED;
  }

  // If the trust settings are scoped to a specific policy (via
  // kSecTrustSettingsPolicy), ensure that the policy is the same policy as
  // |kSecPolicyAppleSSL|. If there is no kSecTrustSettingsPolicy key, it's
  // considered a match for all policies.
  if (CFDictionaryContainsKey(trust_dict, kSecTrustSettingsPolicy)) {
    SecPolicyRef policy_ref = reinterpret_cast<SecPolicyRef>(const_cast<void*>(
        CFDictionaryGetValue(trust_dict, kSecTrustSettingsPolicy)));

    if (!policy_ref) {
      return TrustStatus::UNSPECIFIED;
    }

    CFDictionaryRef policy_dict(SecPolicyCopyProperties(policy_ref));

    // kSecPolicyOid is guaranteed to be present in the policy dictionary.
    CFStringRef policy_oid = reinterpret_cast<CFStringRef>(
        const_cast<void*>(CFDictionaryGetValue(policy_dict, kSecPolicyOid)));

    bool matches_ssl = CFEqual(policy_oid, kSecPolicyAppleSSL);
    CFRelease(policy_dict);

    if (!matches_ssl) {
      return TrustStatus::UNSPECIFIED;
    }
  }

  int trust_settings_result = kSecTrustSettingsResultTrustRoot;
  if (CFDictionaryContainsKey(trust_dict, kSecTrustSettingsResult)) {
    CFNumberRef trust_settings_result_ref =
        reinterpret_cast<CFNumberRef>(const_cast<void*>(
            CFDictionaryGetValue(trust_dict, kSecTrustSettingsResult)));

    if (!trust_settings_result_ref ||
        !CFNumberGetValue(trust_settings_result_ref,
                          kCFNumberIntType,
                          &trust_settings_result)) {
      return TrustStatus::UNSPECIFIED;
    }
  }

  // When kSecTrustSettingsResult is absent from the trust dict,
  // Apple docs specify kSecTrustSettingsResultTrustRoot as the default.
  // Refs
  // https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/trust/headers/SecTrustSettings.h#L119-L122
  // This is also enforced at write time for self-signed certs get TrustRoot,
  // and non-self-signed certs cannot have an empty settings,
  // Refs
  // https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecTrustStore.c#L196-L207

  if (trust_settings_result == kSecTrustSettingsResultDeny) {
    return TrustStatus::DISTRUSTED;
  }

  // From
  // https://source.chromium.org/chromium/chromium/src/+/main:net/cert/internal/trust_store_mac.cc;l=144-146
  // This is a bit of a hack: if the cert is self-issued allow either
  // kSecTrustSettingsResultTrustRoot or kSecTrustSettingsResultTrustAsRoot on
  // the basis that SecTrustSetTrustSettings should not allow creating an
  // invalid trust record in the first place. (The spec is that
  // kSecTrustSettingsResultTrustRoot can only be applied to root(self-signed)
  // certs and kSecTrustSettingsResultTrustAsRoot is used for other certs.)
  // This hack avoids having to check the signature on the cert which is slow
  // if using the platform APIs, and may require supporting MD5 signature
  // algorithms on some older OSX versions or locally added roots, which is
  // undesirable in the built-in signature verifier.
  if (is_self_issued) {
    return (trust_settings_result == kSecTrustSettingsResultTrustRoot ||
            trust_settings_result == kSecTrustSettingsResultTrustAsRoot)
               ? TrustStatus::TRUSTED
               : TrustStatus::UNSPECIFIED;
  }

  // kSecTrustSettingsResultTrustAsRoot can only be applied to non-root certs.
  return (trust_settings_result == kSecTrustSettingsResultTrustAsRoot)
             ? TrustStatus::TRUSTED
             : TrustStatus::UNSPECIFIED;
}

TrustStatus IsTrustSettingsTrustedForPolicy(CFArrayRef trust_settings,
                                            bool is_self_issued) {
  // The trust_settings parameter can return a valid but empty CFArrayRef.
  // This empty trust-settings array means “always trust this certificate”
  // with an overall trust setting for the certificate of
  // kSecTrustSettingsResultTrustRoot
  if (CFArrayGetCount(trust_settings) == 0) {
    return is_self_issued ? TrustStatus::TRUSTED : TrustStatus::UNSPECIFIED;
  }

  for (CFIndex i = 0; i < CFArrayGetCount(trust_settings); ++i) {
    CFDictionaryRef trust_dict = reinterpret_cast<CFDictionaryRef>(
        const_cast<void*>(CFArrayGetValueAtIndex(trust_settings, i)));

    TrustStatus trust =
        IsTrustDictionaryTrustedForPolicy(trust_dict, is_self_issued);

    if (trust == TrustStatus::DISTRUSTED || trust == TrustStatus::TRUSTED) {
      return trust;
    }
  }
  return TrustStatus::UNSPECIFIED;
}

bool IsCertificateTrustValid(SecCertificateRef ref) {
  SecTrustRef sec_trust = nullptr;
  CFMutableArrayRef subj_certs =
      CFArrayCreateMutable(nullptr, 1, &kCFTypeArrayCallBacks);
  CFArraySetValueAtIndex(subj_certs, 0, ref);

  // SecTrustEvaluateWithError is used to check whether an individual
  // certificate is trusted by the system — not to validate it for a
  // specific role (server, intermediate, etc.). We just need a minimal
  // policy that guarantees the certificate can be chained to a known
  // trust anchor while filtering out irrelevant certificates.
  //
  // Refs
  // https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecPolicy.c#L1855-L1890
  // SecPolicyCreateSSL (both mark EKU optional):
  //   server=true  -> BasicX509 + serverAuth + anyExtendedKeyUsage + SGC
  //   server=false -> BasicX509 + clientAuth + anyExtendedKeyUsage
  SecPolicyRef policy = SecPolicyCreateSSL(false, nullptr);
  OSStatus ortn =
      SecTrustCreateWithCertificates(subj_certs, policy, &sec_trust);
  bool result = false;
  if (ortn) {
    /* should never happen */
  } else {
    result = SecTrustEvaluateWithError(sec_trust, nullptr);
  }

  if (policy) {
    CFRelease(policy);
  }
  if (sec_trust) {
    CFRelease(sec_trust);
  }
  if (subj_certs) {
    CFRelease(subj_certs);
  }
  return result;
}

bool IsCertificateTrustedForPolicy(X509* cert, SecCertificateRef ref) {
  OSStatus err;

  bool trust_evaluated = false;
  bool is_self_issued = isSelfIssued(cert);

  // Evaluate user trust domain, then admin. User settings can override
  // admin (and both override the system domain, but we don't check that).
  for (const auto& trust_domain :
       {kSecTrustSettingsDomainUser, kSecTrustSettingsDomainAdmin}) {
    CFArrayRef trust_settings = nullptr;
    err = SecTrustSettingsCopyTrustSettings(ref, trust_domain, &trust_settings);

    if (err != errSecSuccess && err != errSecItemNotFound) {
      fprintf(stderr,
              "ERROR: failed to copy trust settings of system certificate%d\n",
              err);
      continue;
    }

    if (err == errSecSuccess && trust_settings != nullptr) {
      TrustStatus result =
          IsTrustSettingsTrustedForPolicy(trust_settings, is_self_issued);
      if (result != TrustStatus::UNSPECIFIED) {
        CFRelease(trust_settings);
        return result == TrustStatus::TRUSTED;
      }
    }

    // An empty trust settings array isn’t the same as no trust settings,
    // where the trust_settings parameter returns NULL.
    // No trust-settings array means
    // “this certificate must be verifiable using a known trusted certificate”.
    if (trust_settings == nullptr && !trust_evaluated) {
      bool result = IsCertificateTrustValid(ref);
      if (result) {
        return true;
      }
      // no point re-evaluating this in the admin domain
      trust_evaluated = true;
    } else if (trust_settings) {
      CFRelease(trust_settings);
    }
  }
  return false;
}

// Checks if a certificate has expired.
// Returns true if the certificate's notAfter date is in the past.
static bool IsCertificateExpired(X509* cert) {
  // X509_cmp_current_time returns:
  // -1 if the time is in the past (expired)
  //  0 if there was an error
  //  1 if the time is in the future (not yet expired)
  const ASN1_TIME* not_after = X509_get0_notAfter(cert);
  if (not_after == nullptr) {
    return false;
  }
  int cmp = X509_cmp_current_time(not_after);
  return cmp < 0;
}

void ReadMacOSKeychainCertificates(
    std::vector<ncrypto::X509Pointer>* system_root_certificates_X509) {
  CFTypeRef search_keys[] = {kSecClass, kSecMatchLimit, kSecReturnRef};
  CFTypeRef search_values[] = {
      kSecClassCertificate, kSecMatchLimitAll, kCFBooleanTrue};
  CFDictionaryRef search = CFDictionaryCreate(kCFAllocatorDefault,
                                              search_keys,
                                              search_values,
                                              3,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

  CFArrayRef curr_anchors = nullptr;
  OSStatus ortn =
      SecItemCopyMatching(search, reinterpret_cast<CFTypeRef*>(&curr_anchors));
  CFRelease(search);

  if (ortn) {
    per_process::Debug(DebugCategory::CRYPTO,
                       "Cannot read certificates from system because "
                       "SecItemCopyMatching failed %d\n",
                       ortn);
    return;
  }

  CFIndex count = CFArrayGetCount(curr_anchors);

  // Track seen certificates to detect duplicates (same cert in multiple
  // keychains). Non-owning set -- the vector owns the certs.
  auto x509_raw_less = [](const X509* a, const X509* b) {
    return X509_cmp(const_cast<X509*>(a), const_cast<X509*>(b)) < 0;
  };
  std::set<X509*, decltype(x509_raw_less)> seen_certs(x509_raw_less);

  for (int i = 0; i < count; ++i) {
    SecCertificateRef cert_ref = reinterpret_cast<SecCertificateRef>(
        const_cast<void*>(CFArrayGetValueAtIndex(curr_anchors, i)));

    CFDataRef der_data = SecCertificateCopyData(cert_ref);
    if (!der_data) {
      per_process::Debug(DebugCategory::CRYPTO,
                         "Skipping read of a system certificate "
                         "because SecCertificateCopyData failed\n");
      continue;
    }
    auto data_buffer_pointer = CFDataGetBytePtr(der_data);

    ncrypto::X509Pointer cert(
        d2i_X509(nullptr, &data_buffer_pointer, CFDataGetLength(der_data)));
    CFRelease(der_data);

    if (!cert) {
      per_process::Debug(DebugCategory::CRYPTO,
                         "Skipping read of a system certificate "
                         "because decoding failed\n");
      continue;
    }

    bool is_valid = IsCertificateTrustedForPolicy(cert.get(), cert_ref);
    if (!is_valid) {
      continue;
    }

    // Skip duplicate certificates.
    auto [it, inserted] = seen_certs.insert(cert.get());
    if (!inserted) {
      continue;
    }

    // Skip expired certificates.
    if (IsCertificateExpired(cert.get())) {
      per_process::Debug(DebugCategory::CRYPTO,
                         "Skipping expired system certificate\n");
      seen_certs.erase(it);
      continue;
    }

    system_root_certificates_X509->emplace_back(std::move(cert));
  }
  CFRelease(curr_anchors);
}
#endif  // __APPLE__

#ifdef _WIN32

// Returns true if the cert can be used for server authentication, based on
// certificate properties.
//
// While there are a variety of certificate properties that can affect how
// trust is computed, the main property is CERT_ENHKEY_USAGE_PROP_ID, which
// is intersected with the certificate's EKU extension (if present).
// The intersection is documented in the Remarks section of
// CertGetEnhancedKeyUsage, and is as follows:
// - No EKU property, and no EKU extension = Trusted for all purpose
// - Either an EKU property, or EKU extension, but not both = Trusted only
//   for the listed purposes
// - Both an EKU property and an EKU extension = Trusted for the set
//   intersection of the listed purposes
// CertGetEnhancedKeyUsage handles this logic, and if an empty set is
// returned, the distinction between the first and third case can be
// determined by GetLastError() returning CRYPT_E_NOT_FOUND.
//
// See:
// https://docs.microsoft.com/en-us/windows/win32/api/wincrypt/nf-wincrypt-certgetenhancedkeyusage
//
// If we run into any errors reading the certificate properties, we fail
// closed.
bool IsCertTrustedForServerAuth(PCCERT_CONTEXT cert) {
  DWORD usage_size = 0;

  if (!CertGetEnhancedKeyUsage(cert, 0, nullptr, &usage_size)) {
    return false;
  }

  std::vector<BYTE> usage_bytes(usage_size);
  CERT_ENHKEY_USAGE* usage =
      reinterpret_cast<CERT_ENHKEY_USAGE*>(usage_bytes.data());
  if (!CertGetEnhancedKeyUsage(cert, 0, usage, &usage_size)) {
    return false;
  }

  if (usage->cUsageIdentifier == 0) {
    // check GetLastError
    HRESULT error_code = GetLastError();

    switch (error_code) {
      case CRYPT_E_NOT_FOUND:
        return true;
      case S_OK:
        return false;
      default:
        return false;
    }
  }

  // SAFETY: `usage->rgpszUsageIdentifier` is an array of LPSTR (pointer to null
  // terminated string) of length `usage->cUsageIdentifier`.
  for (DWORD i = 0; i < usage->cUsageIdentifier; ++i) {
    std::string_view eku(usage->rgpszUsageIdentifier[i]);
    if ((eku == szOID_PKIX_KP_SERVER_AUTH) ||
        (eku == szOID_ANY_ENHANCED_KEY_USAGE)) {
      return true;
    }
  }

  return false;
}

void GatherCertsForLocation(std::vector<ncrypto::X509Pointer>* vector,
                            DWORD location,
                            LPCWSTR store_name) {
  if (!(location == CERT_SYSTEM_STORE_LOCAL_MACHINE ||
        location == CERT_SYSTEM_STORE_LOCAL_MACHINE_GROUP_POLICY ||
        location == CERT_SYSTEM_STORE_LOCAL_MACHINE_ENTERPRISE ||
        location == CERT_SYSTEM_STORE_CURRENT_USER ||
        location == CERT_SYSTEM_STORE_CURRENT_USER_GROUP_POLICY)) {
    return;
  }

  DWORD flags =
      location | CERT_STORE_OPEN_EXISTING_FLAG | CERT_STORE_READONLY_FLAG;

  HCERTSTORE opened_store(
      CertOpenStore(CERT_STORE_PROV_SYSTEM,
                    0,
                    // The Windows API only accepts NULL for hCryptProv.
                    NULL, /* NOLINT (readability/null_usage) */
                    flags,
                    store_name));
  if (!opened_store) {
    return;
  }

  auto cleanup = OnScopeLeave(
      [opened_store]() { CHECK_EQ(CertCloseStore(opened_store, 0), TRUE); });

  PCCERT_CONTEXT cert_from_store = nullptr;
  while ((cert_from_store = CertEnumCertificatesInStore(
              opened_store, cert_from_store)) != nullptr) {
    if (!IsCertTrustedForServerAuth(cert_from_store)) {
      continue;
    }
    const unsigned char* cert_data =
        reinterpret_cast<const unsigned char*>(cert_from_store->pbCertEncoded);
    const size_t cert_size = cert_from_store->cbCertEncoded;

    ncrypto::X509Pointer x509(d2i_X509(nullptr, &cert_data, cert_size));
    if (!x509) {
      per_process::Debug(DebugCategory::CRYPTO,
                         "Skipping read of a system certificate "
                         "because decoding failed\n");
    } else {
      vector->emplace_back(std::move(x509));
    }
  }
}

void ReadWindowsCertificates(
    std::vector<ncrypto::X509Pointer>* system_root_certificates_X509) {
  // TODO(joyeecheung): match Chromium's policy, collect more certificates
  // from user-added CAs and support disallowed (revoked) certificates.

  // Grab the user-added roots.
  GatherCertsForLocation(
      system_root_certificates_X509, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"ROOT");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE_GROUP_POLICY,
                         L"ROOT");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE_ENTERPRISE,
                         L"ROOT");
  GatherCertsForLocation(
      system_root_certificates_X509, CERT_SYSTEM_STORE_CURRENT_USER, L"ROOT");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_CURRENT_USER_GROUP_POLICY,
                         L"ROOT");

  // Grab the intermediate certs
  GatherCertsForLocation(
      system_root_certificates_X509, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"CA");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE_GROUP_POLICY,
                         L"CA");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE_ENTERPRISE,
                         L"CA");
  GatherCertsForLocation(
      system_root_certificates_X509, CERT_SYSTEM_STORE_CURRENT_USER, L"CA");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_CURRENT_USER_GROUP_POLICY,
                         L"CA");

  // Grab the user-added trusted server certs. Trusted end-entity certs are
  // only allowed for server auth in the "local machine" store, but not in the
  // "current user" store.
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE,
                         L"TrustedPeople");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE_GROUP_POLICY,
                         L"TrustedPeople");
  GatherCertsForLocation(system_root_certificates_X509,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE_ENTERPRISE,
                         L"TrustedPeople");
}
#endif

static void LoadCertsFromDir(std::vector<ncrypto::X509Pointer>* certs,
                             std::string_view cert_dir) {
  uv_fs_t dir_req;
  auto cleanup = OnScopeLeave([&dir_req]() { uv_fs_req_cleanup(&dir_req); });
  int err = uv_fs_scandir(nullptr, &dir_req, cert_dir.data(), 0, nullptr);
  if (err < 0) {
    fprintf(stderr,
            "Cannot open directory %s to load OpenSSL certificates.\n",
            cert_dir.data());
    return;
  }

  for (;;) {
    uv_dirent_t ent;

    int r = uv_fs_scandir_next(&dir_req, &ent);
    if (r == UV_EOF) {
      break;
    }
    if (r < 0) {
      char message[64];
      uv_strerror_r(r, message, sizeof(message));
      fprintf(stderr,
              "Cannot scan directory %s to load OpenSSL certificates.\n",
              cert_dir.data());
      return;
    }

    uv_fs_t stats_req;
    std::string file_path = std::string(cert_dir) + "/" + ent.name;
    int stats_r = uv_fs_stat(nullptr, &stats_req, file_path.c_str(), nullptr);
    if (stats_r == 0 &&
        (static_cast<uv_stat_t*>(stats_req.ptr)->st_mode & S_IFREG)) {
      LoadCertsFromFile(certs, file_path.c_str());
    }
    uv_fs_req_cleanup(&stats_req);
  }
}

// Loads CA certificates from the default certificate paths respected by
// OpenSSL.
void GetOpenSSLSystemCertificates(
    std::vector<ncrypto::X509Pointer>* system_store_certs) {
  std::string cert_file;
  // While configurable when OpenSSL is built, this is usually SSL_CERT_FILE.
  if (!credentials::SafeGetenv(X509_get_default_cert_file_env(), &cert_file)) {
    // This is usually /etc/ssl/cert.pem if we are using the OpenSSL statically
    // linked and built with default configurations.
    cert_file = X509_get_default_cert_file();
  }

  std::string cert_dir;
  // While configurable when OpenSSL is built, this is usually SSL_CERT_DIR.
  if (!credentials::SafeGetenv(X509_get_default_cert_dir_env(), &cert_dir)) {
    // This is usually /etc/ssl/certs if we are using the OpenSSL statically
    // linked and built with default configurations.
    cert_dir = X509_get_default_cert_dir();
  }

  if (!cert_file.empty()) {
    LoadCertsFromFile(system_store_certs, cert_file.c_str());
  }

  if (!cert_dir.empty()) {
    LoadCertsFromDir(system_store_certs, cert_dir.c_str());
  }
}

static std::vector<ncrypto::X509Pointer> InitializeBundledRootCertificates() {
  // Read the bundled certificates in node_root_certs.h into
  // bundled_root_certs_vector.
  std::vector<ncrypto::X509Pointer> bundled_root_certs;
  size_t bundled_root_cert_count = arraysize(root_certs);
  bundled_root_certs.reserve(bundled_root_cert_count);
  for (size_t i = 0; i < bundled_root_cert_count; i++) {
    ncrypto::X509Pointer x509(PEM_read_bio_X509(
        NodeBIO::NewFixed(root_certs[i], strlen(root_certs[i])).get(),
        nullptr,  // no re-use of X509 structure
        NoPasswordCallback,
        nullptr));  // no callback data

    // Parse errors from the built-in roots are fatal.
    CHECK(x509);

    bundled_root_certs.emplace_back(std::move(x509));
  }
  return bundled_root_certs;
}

// TODO(joyeecheung): it is a bit excessive to do this PEM -> X509
// dance when we could've just pass everything around in binary. Change the
// root_certs to be embedded as DER so that we can save the serialization
// and deserialization.
static std::vector<ncrypto::X509Pointer>& GetBundledRootCertificates() {
  // Use function-local static to guarantee thread safety.
  static std::vector<ncrypto::X509Pointer> bundled_root_certs =
      InitializeBundledRootCertificates();
  has_cached_bundled_root_certs.store(true);
  return bundled_root_certs;
}

static std::vector<ncrypto::X509Pointer> InitializeSystemStoreCertificates() {
  std::vector<ncrypto::X509Pointer> system_store_certs;
#ifdef __APPLE__
  ReadMacOSKeychainCertificates(&system_store_certs);
#endif
#ifdef _WIN32
  ReadWindowsCertificates(&system_store_certs);
#endif
#if !defined(__APPLE__) && !defined(_WIN32)
  GetOpenSSLSystemCertificates(&system_store_certs);
#endif
  return system_store_certs;
}

static std::vector<ncrypto::X509Pointer>& GetSystemStoreCACertificates() {
  // Use function-local static to guarantee thread safety.
  static std::vector<ncrypto::X509Pointer> system_store_certs =
      InitializeSystemStoreCertificates();
  has_cached_system_root_certs.store(true);
  return system_store_certs;
}

static std::vector<ncrypto::X509Pointer> InitializeExtraCACertificates() {
  std::vector<ncrypto::X509Pointer> extra_certs;
  unsigned long err = LoadCertsFromFile(  // NOLINT(runtime/int)
      &extra_certs,
      extra_root_certs_file.c_str());
  if (err) {
    char buf[256];
    ERR_error_string_n(err, buf, sizeof(buf));
    fprintf(stderr,
            "Warning: Ignoring extra certs from `%s`, load failed: %s\n",
            extra_root_certs_file.c_str(),
            buf);
  }
  return extra_certs;
}

static std::vector<ncrypto::X509Pointer>& GetExtraCACertificates() {
  // Use function-local static to guarantee thread safety.
  static std::vector<ncrypto::X509Pointer> extra_certs =
      InitializeExtraCACertificates();
  has_cached_extra_root_certs.store(true);
  return extra_certs;
}

static void LoadCACertificates(void* data) {
  per_process::Debug(DebugCategory::CRYPTO,
                     "Started loading bundled root certificates off-thread\n");
  GetBundledRootCertificates();

  if (!extra_root_certs_file.empty()) {
    per_process::Debug(DebugCategory::CRYPTO,
                       "Started loading extra root certificates off-thread\n");
    GetExtraCACertificates();
  }
}

static void LoadSystemCACertificates(void* data) {
  per_process::Debug(DebugCategory::CRYPTO,
                     "Started loading system root certificates off-thread\n");
  GetSystemStoreCACertificates();
}

static std::atomic<bool> tried_cert_loading_off_thread = false;
static std::atomic<bool> cert_loading_thread_started = false;
static std::atomic<bool> tried_system_cert_loading_off_thread = false;
static std::atomic<bool> system_cert_loading_thread_started = false;
static Mutex start_cert_loading_thread_mutex;
static Mutex start_system_cert_loading_thread_mutex;
static uv_thread_t cert_loading_thread;
static uv_thread_t system_cert_loading_thread;

void StartLoadingCertificatesOffThread(
    const FunctionCallbackInfo<Value>& args) {
  // Load the CA certificates eagerly off the main thread to avoid
  // blocking the main thread when the first TLS connection is made. We
  // don't need to wait for the thread to finish with code here, as
  // Get*CACertificates() functions has a function-local static and any
  // actual user of it will wait for that to complete initialization.

  // --use-openssl-ca is mutually exclusive with --use-bundled-ca and
  // --use-system-ca. If it's set, no need to optimize with off-thread
  // loading.
  {
    Mutex::ScopedLock cli_lock(node::per_process::cli_options_mutex);
    if (per_process::cli_options->ssl_openssl_cert_store) {
      return;
    }
  }

  Environment* env = Environment::GetCurrent(args);
  const bool use_system_ca = env != nullptr && env->options()->use_system_ca;
  per_process::Debug(
      DebugCategory::CRYPTO, "StartLoadingCertificatesOffThread env=%p\n", env);
  // Only try to start the thread once. If it ever fails, we won't try again.
  // Quick check, if it's already tried, no need to lock.
  if (!tried_cert_loading_off_thread.load()) {
    Mutex::ScopedLock lock(start_cert_loading_thread_mutex);
    // Check again under the lock.
    if (!tried_cert_loading_off_thread.load()) {
      tried_cert_loading_off_thread.store(true);
      int r =
          uv_thread_create(&cert_loading_thread, LoadCACertificates, nullptr);
      cert_loading_thread_started.store(r == 0);
      if (r != 0) {
        FPrintF(stderr,
                "Warning: Failed to load CA certificates off thread: %s\n",
                uv_strerror(r));
      }
    }
  }

  // If the system CA list hasn't been loaded off-thread yet, allow a worker
  // enabling --use-system-ca to trigger its off-thread loading.
  // Quick check, if it's already tried, no need to lock.
  if (use_system_ca && !has_cached_system_root_certs.load() &&
      !tried_system_cert_loading_off_thread.load()) {
    Mutex::ScopedLock lock(start_system_cert_loading_thread_mutex);
    if (!has_cached_system_root_certs.load() &&
        !tried_system_cert_loading_off_thread.load()) {
      tried_system_cert_loading_off_thread.store(true);
      int r = uv_thread_create(
          &system_cert_loading_thread, LoadSystemCACertificates, nullptr);
      system_cert_loading_thread_started.store(r == 0);
      if (r != 0) {
        FPrintF(
            stderr,
            "Warning: Failed to load system CA certificates off thread: %s\n",
            uv_strerror(r));
      }
    }
  }
}

// Due to historical reasons the various options of CA certificates
// may invalid one another. The current rule is:
// 1. If the configure-time option --openssl-use-def-ca-store is NOT used
//    (default):
//    a. If the runtime option --use-openssl-ca is used, load the
//       CA certificates from the default locations respected by OpenSSL.
//    b. Otherwise, --use-bundled-ca is assumed to be the default, and we
//       use the bundled CA certificates.
// 2. If the configure-time option --openssl-use-def-ca-store IS used,
//    --use-openssl-ca is assumed to be the default, with the default
//    location set to the path specified by the configure-time option.
// 3. --use-openssl-ca and --use-bundled-ca are mutually exclusive.
// 4. --use-openssl-ca and --use-system-ca are mutually exclusive.
// 5. --use-bundled-ca and --use-system-ca can be used together.
//    The certificates can be combined.
// 6. Independent of all other flags, NODE_EXTRA_CA_CERTS always
//    adds extra certificates from the specified path, so it works
//    with all the other flags.
// 7. Certificates from --use-bundled-ca, --use-system-ca and
//    NODE_EXTRA_CA_CERTS are cached after first load. Certificates
//    from --use-openssl-ca are not cached and always reloaded from
//    disk.
// 8. If users have reset the root cert store by calling
//    tls.setDefaultCACertificates(), the store will be populated with
//    the certificates provided by users.
// TODO(joyeecheung): maybe these rules need a bit of consolidation?
X509_STORE* NewRootCertStore(Environment* env) {
  X509_STORE* store = X509_STORE_new();
  CHECK_NOT_NULL(store);

  // If the root cert store is already reset by users through
  // tls.setDefaultCACertificates(), just create a copy from the
  // user-provided certificates.
  const X509Set* certs_from_users =
      env != nullptr ? GetRootCertStore(env)->certs_from_users.get() : nullptr;
  if (certs_from_users != nullptr) {
    for (const auto& cert : *certs_from_users) {
      CHECK_EQ(1, X509_STORE_add_cert(store, cert.get()));
    }
    return store;
  }

#ifdef NODE_OPENSSL_SYSTEM_CERT_PATH
  if constexpr (sizeof(NODE_OPENSSL_SYSTEM_CERT_PATH) > 1) {
    ERR_set_mark();
    X509_STORE_load_locations(store, NODE_OPENSSL_SYSTEM_CERT_PATH, nullptr);
    ERR_pop_to_mark();
  }
#endif

  bool use_system_ca = false;
  bool ssl_openssl_cert_store = false;
  {
    Mutex::ScopedLock cli_lock(node::per_process::cli_options_mutex);
    ssl_openssl_cert_store = per_process::cli_options->ssl_openssl_cert_store;
    if (env != nullptr) {
      use_system_ca = env->options()->use_system_ca;
    } else if (per_process::cli_options->per_isolate != nullptr &&
               per_process::cli_options->per_isolate->per_env != nullptr) {
      use_system_ca =
          per_process::cli_options->per_isolate->per_env->use_system_ca;
    }
  }
  if (ssl_openssl_cert_store) {
    CHECK_EQ(1, X509_STORE_set_default_paths(store));
  } else {
    for (const auto& cert : GetBundledRootCertificates()) {
      CHECK_EQ(1, X509_STORE_add_cert(store, cert.get()));
    }
    if (use_system_ca) {
      for (const auto& cert : GetSystemStoreCACertificates()) {
        CHECK_EQ(1, X509_STORE_add_cert(store, cert.get()));
      }
    }
  }

  if (!extra_root_certs_file.empty()) {
    for (const auto& cert : GetExtraCACertificates()) {
      CHECK_EQ(1, X509_STORE_add_cert(store, cert.get()));
    }
  }

  return store;
}

void CleanupCachedRootCertificates() {
  // Serialize with starters to avoid the race window.
  {
    Mutex::ScopedLock lock(start_cert_loading_thread_mutex);
    if (tried_cert_loading_off_thread.load() &&
        cert_loading_thread_started.load()) {
      uv_thread_join(&cert_loading_thread);
    }
  }
  {
    Mutex::ScopedLock lock(start_system_cert_loading_thread_mutex);
    if (tried_system_cert_loading_off_thread.load() &&
        system_cert_loading_thread_started.load()) {
      uv_thread_join(&system_cert_loading_thread);
    }
  }

  if (has_cached_bundled_root_certs.load()) {
    GetBundledRootCertificates().clear();
  }
  if (has_cached_system_root_certs.load()) {
    GetSystemStoreCACertificates().clear();
  }
  if (has_cached_extra_root_certs.load()) {
    GetExtraCACertificates().clear();
  }
}

void GetBundledRootCertificates(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  Local<Value> result[arraysize(root_certs)];

  for (size_t i = 0; i < arraysize(root_certs); i++) {
    if (!String::NewFromOneByte(
            env->isolate(),
            reinterpret_cast<const uint8_t*>(root_certs[i]))
            .ToLocal(&result[i])) {
      return;
    }
  }

  args.GetReturnValue().Set(
      Array::New(env->isolate(), result, arraysize(root_certs)));
}

bool ArrayOfStringsToX509s(Local<Context> context,
                           Local<Array> cert_array,
                           std::vector<ncrypto::X509Pointer>* certs) {
  ClearErrorOnReturn clear_error_on_return;
  Isolate* isolate = Isolate::GetCurrent();
  Environment* env = Environment::GetCurrent(context);
  uint32_t array_length = cert_array->Length();

  std::vector<v8::Global<Value>> cert_items;
  if (FromV8Array(context, cert_array, &cert_items).IsNothing()) {
    return false;
  }

  for (uint32_t i = 0; i < array_length; i++) {
    Local<Value> cert_val = cert_items[i].Get(isolate);
    // Parse the PEM certificate.
    BIOPointer bio(LoadBIO(env, cert_val));
    if (!bio) {
      ThrowCryptoError(env, ERR_get_error(), "Failed to load certificate data");
      return false;
    }

    // Read all certificates from this PEM string
    size_t start = certs->size();
    auto err = LoadCertsFromBIO(certs, std::move(bio));
    if (err != 0) {
      certs->erase(certs->begin() + start, certs->end());
      ThrowCryptoError(env, err, "Failed to parse certificate");
      return false;
    }
  }

  return true;
}

template <typename It>
MaybeLocal<Array> X509sToArrayOfStrings(Environment* env,
                                        It first,
                                        It last,
                                        size_t size) {
  ClearErrorOnReturn clear_error_on_return;
  EscapableHandleScope scope(env->isolate());

  LocalVector<Value> result(env->isolate(), size);
  size_t i = 0;
  for (It cur = first; cur != last; ++cur, ++i) {
    X509View view(cur->get());
    auto pem_bio = view.toPEM();
    if (!pem_bio) {
      ThrowCryptoError(env, ERR_get_error(), "X509 to PEM conversion");
      return MaybeLocal<Array>();
    }

    char* pem_data = nullptr;
    auto pem_size = BIO_get_mem_data(pem_bio.get(), &pem_data);
    if (pem_size <= 0 || !pem_data) {
      ThrowCryptoError(env, ERR_get_error(), "Reading PEM data");
      return MaybeLocal<Array>();
    }
    // PEM is base64-encoded, so it must be one-byte.
    if (!String::NewFromOneByte(env->isolate(),
                                reinterpret_cast<uint8_t*>(pem_data),
                                v8::NewStringType::kNormal,
                                pem_size)
             .ToLocal(&result[i])) {
      return MaybeLocal<Array>();
    }
  }
  return scope.Escape(Array::New(env->isolate(), result.data(), result.size()));
}

void GetUserRootCertificates(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  const auto& certs_from_users = GetRootCertStore(env)->certs_from_users;
  CHECK(certs_from_users);
  Local<Array> results;
  if (X509sToArrayOfStrings(env,
                            certs_from_users->begin(),
                            certs_from_users->end(),
                            certs_from_users->size())
          .ToLocal(&results)) {
    args.GetReturnValue().Set(results);
  }
}

void ResetRootCertStore(const FunctionCallbackInfo<Value>& args) {
  Local<Context> context = args.GetIsolate()->GetCurrentContext();
  CHECK(args[0]->IsArray());
  Local<Array> cert_array = args[0].As<Array>();
  Environment* env = Environment::GetCurrent(context);
  RootCertStore* root_certs = GetRootCertStore(env);

  if (cert_array->Length() == 0) {
    // If the array is empty, just clear the user certs and reset the store.
    root_certs->store.reset();
    root_certs->certs_from_users = std::make_unique<X509Set>();
    return;
  }

  // Parse certificates from the array
  auto certs = std::make_unique<std::vector<ncrypto::X509Pointer>>();
  if (!ArrayOfStringsToX509s(context, cert_array, certs.get())) {
    // Error already thrown by ArrayOfStringsToX509s
    return;
  }

  if (certs->empty()) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "No valid certificates found in the provided array");
  }

  auto new_set = std::make_unique<X509Set>();
  for (auto& cert : *certs) {
    new_set->insert(std::move(cert));
    // Duplicates are freed automatically when the moved-from pointer
    // is not consumed by insert (element already exists).
  }

  root_certs->certs_from_users = std::move(new_set);

  // Reset the root cert store so it will be recreated with the new
  // certificates.
  root_certs->store.reset();
}

void GetSystemCACertificates(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  Local<Array> results;
  auto& certs = GetSystemStoreCACertificates();
  if (X509sToArrayOfStrings(env, certs.begin(), certs.end(), certs.size())
          .ToLocal(&results)) {
    args.GetReturnValue().Set(results);
  }
}

void GetExtraCACertificates(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  if (extra_root_certs_file.empty()) {
    return args.GetReturnValue().Set(Array::New(env->isolate()));
  }
  Local<Array> results;
  auto& certs = GetExtraCACertificates();
  if (X509sToArrayOfStrings(env, certs.begin(), certs.end(), certs.size())
          .ToLocal(&results)) {
    args.GetReturnValue().Set(results);
  }
}

bool SecureContext::HasInstance(Environment* env, const Local<Value>& value) {
  return GetConstructorTemplate(env)->HasInstance(value);
}

Local<FunctionTemplate> SecureContext::GetConstructorTemplate(
    Environment* env) {
  Local<FunctionTemplate> tmpl = env->secure_context_constructor_template();
  if (tmpl.IsEmpty()) {
    Isolate* isolate = env->isolate();
    tmpl = NewFunctionTemplate(isolate, New);
    tmpl->InstanceTemplate()->SetInternalFieldCount(
        SecureContext::kInternalFieldCount);
    tmpl->SetClassName(FIXED_ONE_BYTE_STRING(env->isolate(), "SecureContext"));

    SetProtoMethod(isolate, tmpl, "init", Init);
    SetProtoMethod(isolate, tmpl, "setKey", SetKey);
    SetProtoMethod(isolate, tmpl, "setCert", SetCert);
    SetProtoMethod(isolate, tmpl, "addCACert", AddCACert);
    SetProtoMethod(isolate, tmpl, "useOwnCA", UseOwnCA);
    SetProtoMethod(
        isolate, tmpl, "setAllowPartialTrustChain", SetAllowPartialTrustChain);
    SetProtoMethod(isolate, tmpl, "addCRL", AddCRL);
    SetProtoMethod(isolate, tmpl, "addRootCerts", AddRootCerts);
    SetProtoMethod(isolate, tmpl, "setCipherSuites", SetCipherSuites);
    SetProtoMethod(isolate, tmpl, "setCiphers", SetCiphers);
    SetProtoMethod(isolate, tmpl, "setSigalgs", SetSigalgs);
    SetProtoMethod(isolate, tmpl, "setECDHCurve", SetECDHCurve);
    SetProtoMethod(isolate, tmpl, "setDHParam", SetDHParam);
    SetProtoMethod(isolate, tmpl, "setMaxProto", SetMaxProto);
    SetProtoMethod(isolate, tmpl, "setMinProto", SetMinProto);
    SetProtoMethod(isolate, tmpl, "getMaxProto", GetMaxProto);
    SetProtoMethod(isolate, tmpl, "getMinProto", GetMinProto);
    SetProtoMethod(isolate, tmpl, "setOptions", SetOptions);
    SetProtoMethod(isolate, tmpl, "setSessionIdContext", SetSessionIdContext);
    SetProtoMethod(isolate, tmpl, "setSessionTimeout", SetSessionTimeout);
    SetProtoMethod(
        isolate, tmpl, "setCertificateCompression", SetCertificateCompression);
    SetProtoMethod(isolate, tmpl, "close", Close);
    SetProtoMethod(isolate, tmpl, "loadPKCS12", LoadPKCS12);
    SetProtoMethod(isolate, tmpl, "setTicketKeys", SetTicketKeys);
    SetProtoMethod(
        isolate, tmpl, "enableTicketKeyCallback", EnableTicketKeyCallback);

    SetProtoMethodNoSideEffect(isolate, tmpl, "getTicketKeys", GetTicketKeys);
    SetProtoMethodNoSideEffect(
        isolate, tmpl, "getCertificate", GetCertificate<true>);
    SetProtoMethodNoSideEffect(
        isolate, tmpl, "getIssuer", GetCertificate<false>);

#define SET_INTEGER_CONSTANTS(name, value)                                     \
  tmpl->Set(FIXED_ONE_BYTE_STRING(isolate, name),                              \
            Integer::NewFromUnsigned(isolate, value));
    SET_INTEGER_CONSTANTS("kTicketKeyReturnIndex", kTicketKeyReturnIndex);
    SET_INTEGER_CONSTANTS("kTicketKeyHMACIndex", kTicketKeyHMACIndex);
    SET_INTEGER_CONSTANTS("kTicketKeyAESIndex", kTicketKeyAESIndex);
    SET_INTEGER_CONSTANTS("kTicketKeyNameIndex", kTicketKeyNameIndex);
    SET_INTEGER_CONSTANTS("kTicketKeyIVIndex", kTicketKeyIVIndex);
  #undef SET_INTEGER_CONSTANTS

    Local<FunctionTemplate> ctx_getter_templ = FunctionTemplate::New(
        isolate, CtxGetter, Local<Value>(), Signature::New(isolate, tmpl));

    tmpl->PrototypeTemplate()->SetAccessorProperty(
        FIXED_ONE_BYTE_STRING(isolate, "_external"),
        ctx_getter_templ,
        Local<FunctionTemplate>(),
        static_cast<PropertyAttribute>(ReadOnly | DontDelete));

    env->set_secure_context_constructor_template(tmpl);
  }
  return tmpl;
}

namespace {

constexpr size_t kSpkiHashLength = 32;  // SHA-256
using SpkiHash = std::array<uint8_t, kSpkiHashLength>;

// SHA-256 hashes of SubjectPublicKeyInfos that must never appear in a
// verified chain, regardless of what the trust store says. Each entry is
// the digest of the DER-encoded SPKI (what i2d_X509_PUBKEY produces).
//
// These are the eMudhra/emSign intermediates whose private keys were
// reported compromised in October 2026. Node.js has no equivalent of the
// browsers' CRLSet/OneCRL and no default online revocation checking, so a
// chain through one of these keys would otherwise still verify as long as
// it reaches a bundled root. The same list is shipped by Go
// (CVE-2026-111943, golang/go#82345) and Electron (electron/electron#55126).
// Each entry is annotated with the certificate fingerprint and subject from
// the public revocation records, for cross-referencing with CCADB.
constexpr SpkiHash kBlockedSPKIs[] = {
    // 0164d7ceae5bb909c272af151ff44b1177ae9b47d9424b94f1d9558c30934d19
    // C=US, O=eMudhra Inc, CN=EM DV TLS CA - G3C
    {0x49, 0xdd, 0x35, 0x3d, 0xc2, 0xb9, 0x19, 0xa3, 0x77, 0x06, 0x45,
     0x11, 0x7d, 0x0e, 0x60, 0xc1, 0x61, 0x15, 0xe7, 0xd1, 0xbc, 0x25,
     0x9e, 0xef, 0xe7, 0x34, 0xb0, 0x0e, 0xa4, 0x34, 0xfe, 0x5f},
    // 432ec25f0d28de9006d97bf752f17bbb2cd41f669933fcb072d9a1148d0261f3
    // C=US, O=eMudhra Inc, CN=EM EV TLS CA - G3C
    {0x5c, 0x06, 0x60, 0xa2, 0xb1, 0x64, 0x91, 0x0d, 0x8f, 0xf5, 0x89,
     0xc1, 0x8e, 0x14, 0x55, 0x2e, 0x9e, 0x0e, 0xc2, 0x37, 0xdc, 0xef,
     0xe2, 0xcb, 0x73, 0x6d, 0x41, 0xa4, 0x81, 0x1f, 0x81, 0xa0},
    // cb6e15165ac802e9b3f993f16c25d41f4e81c21ebde71ae1b012ac00bf9c7c3f
    // C=US, O=eMudhra Inc, CN=EM OV TLS CA - G3C
    {0x63, 0xec, 0xef, 0xee, 0x43, 0x1d, 0x49, 0x52, 0x3b, 0xc1, 0x13,
     0x6c, 0x4e, 0x72, 0xd0, 0x20, 0x6a, 0x47, 0x70, 0x86, 0xca, 0xf6,
     0x06, 0xcd, 0x5c, 0xf0, 0x25, 0x68, 0x6c, 0x10, 0x9c, 0xf8},
    // 4b2460a466f95fd40113bcdcca2ceb29b3b093921de45474da7df48874c630b1
    // C=US, O=eMudhra Inc, CN=EM OV CS CA - G3C
    {0x92, 0xc0, 0x63, 0xd6, 0x7e, 0x8f, 0x14, 0xdb, 0x71, 0xd2, 0x88,
     0xe1, 0x12, 0x66, 0xff, 0xda, 0xf6, 0x9c, 0xbf, 0x11, 0x5f, 0x7b,
     0xab, 0x14, 0xf3, 0xbc, 0x2f, 0x68, 0xd2, 0x5e, 0x0e, 0x30},
    // 42c4accd12c4f59597925e1a08a7a90102608543809308d50ec427e118ba1493
    // C=NL, O=eMudhra BV, CN=EM DV TLS CA - G3B
    {0xeb, 0xed, 0x64, 0x75, 0xc2, 0xc2, 0xd8, 0x0f, 0xcb, 0x19, 0x9f,
     0x3f, 0xe8, 0xdd, 0x6e, 0x6b, 0x3c, 0xe6, 0x0b, 0x77, 0xeb, 0x15,
     0xd4, 0xe4, 0x2c, 0x3d, 0xec, 0x0c, 0x6f, 0x5b, 0x51, 0x05},
    // 9e39de2881273acc225a149c72ba3e0f51424963669ab633ee1dc7df5db067b4
    // C=NL, O=eMudhra BV, CN=EM OV CS CA - G3B
    {0xec, 0x4f, 0xfa, 0x1a, 0xd0, 0xac, 0x88, 0x08, 0x13, 0x14, 0xb7,
     0xaa, 0xff, 0xef, 0x6a, 0x91, 0xf9, 0x7c, 0xd5, 0x72, 0x91, 0xbb,
     0x5b, 0xa6, 0x86, 0xc5, 0x41, 0x5f, 0x5e, 0xb4, 0xf6, 0xb6},
    // 98b896625c0c230adeec3eb2cf6aad5001ecf9156a68644e82374ce5833bc25b
    // C=NL, O=eMudhra BV, CN=EM OV TLS CA - G3B
    {0x43, 0xbf, 0xfa, 0x19, 0xd6, 0xef, 0x65, 0x14, 0x51, 0xf6, 0x84,
     0x1e, 0x01, 0x99, 0x31, 0xe9, 0x6f, 0x6f, 0x2e, 0xae, 0xff, 0x28,
     0xab, 0x4b, 0x6f, 0x1c, 0xe4, 0x57, 0x6d, 0xe2, 0x71, 0x7b},
    // e7568fe6e12331f4fd7de61da4c7559d0f8eb192a218d4741a3ba75184333838
    // C=NL, O=eMudhra BV, CN=EM EV TLS CA - G3B
    {0xe0, 0x25, 0x4c, 0x7f, 0xcd, 0xc2, 0x65, 0xe2, 0xf0, 0xf8, 0xa4,
     0x28, 0xda, 0xbb, 0x75, 0xab, 0x4a, 0xe0, 0x39, 0xb4, 0x87, 0x2d,
     0x62, 0xf5, 0xee, 0x57, 0xf0, 0x87, 0x7d, 0x5a, 0x8a, 0x41},
    // Test fixture, not a real CA: test/fixtures/keys/blocked-ca-key.pem.
    // Its private key is public, so blocking it costs nothing and lets
    // test/parallel/test-tls-spki-blocklist.js exercise the real list. The
    // key is pinned in the fixtures Makefile; rotating it means updating
    // this entry too.
    // a6cbb923961eada55c02f104681aeabe52ea1508ece2078aec11d00a5778ce71
    // C=US, ST=CA, L=SF, O=Joyent, OU=Node.js, CN=blocked-ca
    {0x41, 0xc2, 0xd1, 0xc4, 0x24, 0x68, 0x46, 0x6a, 0x54, 0x24, 0x83,
     0x69, 0xf6, 0x65, 0x9a, 0x95, 0x52, 0xc5, 0xa4, 0x16, 0xf8, 0xd5,
     0xfc, 0xd8, 0xdd, 0x55, 0xa8, 0x75, 0xd7, 0x20, 0xaa, 0xc2},
};

enum class SpkiCheck { kAllowed, kBlocked, kError };

// Hashes the DER-encoded SubjectPublicKeyInfo of `cert` and looks it up in
// the blocklist. A failure to encode or hash is reported as kError rather
// than kAllowed so that it cannot be used to slip past the check.
SpkiCheck CheckSPKI(X509* cert) {
  if (cert == nullptr) return SpkiCheck::kAllowed;
  uint8_t* spki = nullptr;
  int spki_len = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &spki);
  if (spki_len <= 0) return SpkiCheck::kError;
  SpkiHash digest;
  unsigned int digest_len = 0;
  int ok = EVP_Digest(spki,
                      static_cast<size_t>(spki_len),
                      digest.data(),
                      &digest_len,
                      Digest::SHA256,
                      nullptr);
  OPENSSL_free(spki);
  if (ok != 1 || digest_len != digest.size()) return SpkiCheck::kError;
  for (const auto& blocked : kBlockedSPKIs) {
    if (digest == blocked) return SpkiCheck::kBlocked;
  }
  return SpkiCheck::kAllowed;
}

// Checks every certificate in `certs`. On kBlocked or kError, `*offender`
// points at the certificate the result applies to and `*depth` is its index
// in `certs`.
SpkiCheck CheckSPKIs(const STACK_OF(X509) * certs,
                     X509** offender,
                     int* depth) {
  if (certs == nullptr) return SpkiCheck::kAllowed;
  for (OPENSSL_SIZE_T i = 0; i < sk_X509_num(certs); i++) {
    X509* cert = sk_X509_value(certs, i);
    SpkiCheck result = CheckSPKI(cert);
    if (result != SpkiCheck::kAllowed) {
      *offender = cert;
      *depth = i;
      return result;
    }
  }
  return SpkiCheck::kAllowed;
}

#ifdef OPENSSL_IS_BORINGSSL
using CRLStack = bssl::UniquePtr<STACK_OF(X509_CRL)>;

int VerifyCRLsIndex() {
  static const int index = SSL_get_ex_new_index(
      0,
      nullptr,
      nullptr,
      nullptr,
      // NOLINTNEXTLINE(runtime/int) -- CRYPTO_EX_free signature.
      [](void*, void* data, CRYPTO_EX_DATA*, int, long, void*) {
        sk_X509_CRL_pop_free(static_cast<STACK_OF(X509_CRL)*>(data),
                             X509_CRL_free);
      });
  CHECK_NE(index, -1);
  return index;
}

STACK_OF(X509_CRL) * GetVerifyCRLs(SSL* ssl) {
  if (ssl == nullptr) return nullptr;
  return static_cast<STACK_OF(X509_CRL)*>(
      SSL_get_ex_data(ssl, VerifyCRLsIndex()));
}

CRLStack CollectVerifyCRLs(X509_STORE_CTX* ctx,
                           const STACK_OF(X509_CRL) * overlay) {
  CRLStack combined(sk_X509_CRL_new_null());
  if (!combined) return {};

  // BoringSSL prefers suitable CRLs configured directly on the verification
  // context over CRLs from its store. Include store CRLs for these issuers so
  // that all candidates for an issuer are considered together.
  auto compare = [](const X509_NAME* a, const X509_NAME* b) {
    return X509_NAME_cmp(a, b) < 0;
  };
  std::set<const X509_NAME*, decltype(compare)> issuers;
  for (const X509_CRL* crl : overlay) {
    const X509_NAME* issuer = X509_CRL_get_issuer(crl);
    if (!issuers.insert(issuer).second) continue;
    MarkPopErrorOnReturn mark_pop_error_on_return;
    CRLStack existing(X509_STORE_CTX_get1_crls(ctx, issuer));
    if (!existing) {
      // A miss is normal when only the overlay has a CRL for this issuer.
      if (ERR_GET_REASON(ERR_peek_last_error()) == ERR_R_MALLOC_FAILURE)
        return {};
      continue;
    }
    for (X509_CRL* entry : existing.get()) {
      if (!bssl::PushToStack(combined.get(), bssl::UpRef(entry))) return {};
    }
  }
  for (X509_CRL* crl : overlay) {
    if (!bssl::PushToStack(combined.get(), bssl::UpRef(crl))) return {};
  }
  return combined;
}
#endif

int ServerCertificateHashesIndex() {
  static const int index = SSL_get_ex_new_index(
      0,
      nullptr,
      nullptr,
      nullptr,
      // NOLINTNEXTLINE(runtime/int) -- CRYPTO_EX_free signature.
      [](void*, void* data, CRYPTO_EX_DATA*, int, long, void*) {
        delete static_cast<ServerCertificateHashes*>(data);
      });
  CHECK_NE(index, -1);
  return index;
}

const ServerCertificateHashes* GetServerCertificateHashes(SSL* ssl) {
  if (ssl == nullptr) return nullptr;
  return static_cast<const ServerCertificateHashes*>(
      SSL_get_ex_data(ssl, ServerCertificateHashesIndex()));
}

int VerifyServerCertificateHashes(X509_STORE_CTX* ctx,
                                  const ServerCertificateHashes& config) {
  X509* leaf = X509_STORE_CTX_get0_cert(ctx);
  if (leaf == nullptr) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
    return 0;
  }

  X509View view(leaf);

  // Per W3C WebTransport custom certificate requirements:
  // 1. Certificate MUST be an X.509v3 certificate.
  auto version = view.getVersion();
  if (!version.has_value() || *version != 3) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }

  // 2. Current time MUST be within the validity period, and the validity
  //    period MUST NOT exceed 14 days (2 weeks).
  auto valid_from = view.getValidFromTime();
  auto valid_to = view.getValidToTime();
  if (!valid_from.has_value() || !valid_to.has_value()) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }
  constexpr int64_t kMaxValiditySeconds = 14 * 24 * 60 * 60;
  if (valid_to.value() < valid_from.value() ||
      (valid_to.value() - valid_from.value()) > kMaxValiditySeconds) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }
#if NCRYPTO_USE_OPENSSL_PROVIDER && OPENSSL_VERSION_PREREQ(4, 0)
  int time_err = X509_V_OK;
  if (X509_check_certificate_times(
          X509_STORE_CTX_get0_param(ctx), leaf, &time_err) != 1) {
    X509_STORE_CTX_set_error(
        ctx, time_err != X509_V_OK ? time_err : X509_V_ERR_UNSPECIFIED);
    return 0;
  }
#elif NCRYPTO_USE_OPENSSL_PROVIDER || NCRYPTO_USE_BORINGSSL
  const int not_before_cmp = X509_cmp_current_time(X509_get0_notBefore(leaf));
  if (not_before_cmp == 0) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_ERROR_IN_CERT_NOT_BEFORE_FIELD);
    return 0;
  }
  if (not_before_cmp > 0) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_CERT_NOT_YET_VALID);
    return 0;
  }
  const int not_after_cmp = X509_cmp_current_time(X509_get0_notAfter(leaf));
  if (not_after_cmp == 0) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_ERROR_IN_CERT_NOT_AFTER_FIELD);
    return 0;
  }
  if (not_after_cmp < 0) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_CERT_HAS_EXPIRED);
    return 0;
  }
#else
#error "Unsupported crypto backend"
#endif

  // 3. Public key MUST NOT be an RSA key (or legacy weak DSA key).
  auto pubkey = view.getPublicKey();
  if (!pubkey.value) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }
  if (pubkey.value.isRsaVariant() || pubkey.value.isA(KeyAlgorithm::DSA)) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }

  // 4. DER-encoded leaf certificate hash MUST match at least one entry.
  bool matched = false;
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int md_len = 0;
  for (const auto& entry : config.hashes) {
    if (X509_digest(leaf, entry.digest, md, &md_len) != 1) {
      X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
      return 0;
    }
    if (md_len == entry.value.size() &&
        memcmp(md, entry.value.data(), md_len) == 0) {
      matched = true;
      break;
    }
  }

  if (!matched) {
    X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }

  X509_STORE_CTX_set_error(ctx, X509_V_OK);
  return 1;
}

// Installed with SSL_CTX_set_cert_verify_callback on every SSL_CTX Node.js
// creates. It wraps X509_verify_cert so that a chain through a blocked
// public key is reported as X509_V_ERR_CERT_REVOKED even when the trust
// store would accept it. The built chain is always checked; when
// verification did not fully succeed (TLSWrap's per-certificate callback
// continues past errors so JS can apply rejectUnauthorized, leaving the
// error set on the context), the leaf and every peer-sent certificate are
// checked too, so the blocklist takes precedence over the original error.
//
// A hit is reported like any other X509_verify_cert error: the error and
// offending certificate are recorded on the context and the per-certificate
// verify callback, if any, decides whether the handshake continues. OpenSSL
// reads the error back into the verify result either way, so
// socket.authorizationError reports CERT_REVOKED.
//
// When serverCertificateHashes are attached to the SSL* (via
// SetServerCertificateHashes), it replaces standard X509_verify_cert chain
// validation with W3C WebTransport custom certificate verification
// (VerifyServerCertificateHashes) while still enforcing the SPKI blocklist on
// the leaf certificate.
//
// This is the only cert-verify callback Node.js installs; keep any other
// per-chain adjustments here, since a second registration would replace it.
int CertVerifyCallback(X509_STORE_CTX* ctx, void*) {
  SSL* ssl = static_cast<SSL*>(
      X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));

  if (const auto* cert_hashes = GetServerCertificateHashes(ssl);
      cert_hashes != nullptr && cert_hashes->configured) {
    X509* leaf = X509_STORE_CTX_get0_cert(ctx);
    int ok = 1;
    if (leaf != nullptr) {
      // Always enforce the SPKI blocklist: a compromised key is rejected even
      // when pinned via serverCertificateHashes, and CERT_REVOKED takes
      // precedence over custom verification errors.
      SpkiCheck spki_result = CheckSPKI(leaf);
      if (spki_result != SpkiCheck::kAllowed) {
        X509_STORE_CTX_set_error(ctx,
                                 spki_result == SpkiCheck::kBlocked
                                     ? X509_V_ERR_CERT_REVOKED
                                     : X509_V_ERR_UNSPECIFIED);
        ok = 0;
      }
    }
    if (ok == 1) {
      ok = VerifyServerCertificateHashes(ctx, *cert_hashes);
    }
    if (ok == 1) return 1;
    auto verify_cb = ssl != nullptr ? SSL_get_verify_callback(ssl) : nullptr;
    if (verify_cb == nullptr) return 0;
    return verify_cb(0, ctx) ? 1 : 0;
  }
#ifdef OPENSSL_IS_BORINGSSL
  CRLStack crls;
  if (const auto* overlay = GetVerifyCRLs(ssl)) {
    crls = CollectVerifyCRLs(ctx, overlay);
    if (!crls) {
      X509_STORE_CTX_set_error(ctx, X509_V_ERR_OUT_OF_MEM);
      return 0;
    }
    X509_STORE_CTX_set0_crls(ctx, crls.get());
    X509_STORE_CTX_set_flags(ctx,
                             X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
  }
#endif
#if !defined(OPENSSL_IS_BORINGSSL) && OPENSSL_VERSION_PREREQ(4, 1)
  X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(ctx);
  const unsigned int flags = X509_VERIFY_PARAM_get_hostflags(param);
  if (!(flags & (X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT |
                 X509_CHECK_FLAG_NEVER_CHECK_SUBJECT))) {
    // tls.checkServerIdentity() falls back to the CN when no DNS SAN exists.
    // OpenSSL 4.1 requires this flag to apply name constraints to that CN.
    ncrypto::DeleteFnPtr<GENERAL_NAMES, GENERAL_NAMES_free> names(
        static_cast<GENERAL_NAMES*>(
            X509_get_ext_d2i(X509_STORE_CTX_get0_cert(ctx),
                             NID_subject_alt_name,
                             nullptr,
                             nullptr)));
    bool has_dns_san = false;
    for (int i = 0; names && i < sk_GENERAL_NAME_num(names.get()); i++) {
      if (sk_GENERAL_NAME_value(names.get(), i)->type == GEN_DNS) {
        has_dns_san = true;
        break;
      }
    }
    if (!has_dns_san) {
      X509_VERIFY_PARAM_set_hostflags(
          param, flags | X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT);
    }
  }
#endif

  int ok = X509_verify_cert(ctx) > 0 ? 1 : 0;
#ifdef OPENSSL_IS_BORINGSSL
  if (crls) X509_STORE_CTX_set0_crls(ctx, nullptr);
#endif
  const bool verified = ok == 1 && X509_STORE_CTX_get_error(ctx) == X509_V_OK;

  // The depth is the offender's index in the built chain (0 = leaf), as
  // X509_verify_cert would report it. For certificates found only in the
  // peer-sent stack their index there is the closest equivalent.
  X509* offender = nullptr;
  int depth = 0;
  SpkiCheck result =
      CheckSPKIs(X509_STORE_CTX_get0_chain(ctx), &offender, &depth);
  if (result == SpkiCheck::kAllowed && !verified) {
    X509* leaf = X509_STORE_CTX_get0_cert(ctx);
    result = CheckSPKI(leaf);
    if (result != SpkiCheck::kAllowed) {
      offender = leaf;
      depth = 0;
    } else {
      result =
          CheckSPKIs(X509_STORE_CTX_get0_untrusted(ctx), &offender, &depth);
    }
  }
  if (result == SpkiCheck::kAllowed) return ok;

  X509_STORE_CTX_set_error(ctx,
                           result == SpkiCheck::kBlocked
                               ? X509_V_ERR_CERT_REVOKED
                               : X509_V_ERR_UNSPECIFIED);
#ifdef OPENSSL_IS_BORINGSSL
  // BoringSSL has no setters for the error depth and current certificate.
  // Node.js' own verify callbacks do not read them, so only the error is
  // recorded there.
  (void)depth;
  (void)offender;
#elif NCRYPTO_USE_OPENSSL_PROVIDER
  X509_STORE_CTX_set_error_depth(ctx, depth);
  X509_STORE_CTX_set_current_cert(ctx, offender);
#else
#error "Unsupported crypto backend"
#endif
  // The per-certificate callback is the one carried by the SSL object; it is
  // what the library installs on the store context before calling this hook.
  auto verify_cb = ssl != nullptr ? SSL_get_verify_callback(ssl) : nullptr;
  if (verify_cb == nullptr) return 0;
  return verify_cb(0, ctx) ? 1 : 0;
}

}  // namespace

void InstallCertVerifyCallback(SSL_CTX* ctx) {
  SSL_CTX_set_cert_verify_callback(ctx, CertVerifyCallback, nullptr);
}

bool SetServerCertificateHashes(SSL* ssl, ServerCertificateHashes hashes) {
  CHECK_NOT_NULL(ssl);
  CHECK(hashes.configured);
  const int index = ServerCertificateHashesIndex();
  auto* existing =
      static_cast<ServerCertificateHashes*>(SSL_get_ex_data(ssl, index));
  auto owned = std::make_unique<ServerCertificateHashes>(std::move(hashes));
  if (SSL_set_ex_data(ssl, index, owned.get()) != 1) {
    return false;
  }
  owned.release();
  delete existing;
  return true;
}

std::optional<ServerCertificateHashes> ParseServerCertificateHashes(
    Environment* env, Local<Array> array) {
  ServerCertificateHashes result;
  uint32_t len = array->Length();
  CHECK_GT(len, 0u);

  result.configured = true;
  result.hashes.reserve(len);

  Local<Context> context = env->context();
  Local<String> algorithm_key =
      FIXED_ONE_BYTE_STRING(env->isolate(), "algorithm");
  Local<String> value_key = FIXED_ONE_BYTE_STRING(env->isolate(), "value");

  for (uint32_t i = 0; i < len; i++) {
    Local<Value> item_val;
    if (!array->Get(context, i).ToLocal(&item_val)) return std::nullopt;
    CHECK(item_val->IsObject());
    Local<Object> item = item_val.As<Object>();

    Local<Value> alg_val;
    Local<Value> hash_val;
    if (!item->Get(context, algorithm_key).ToLocal(&alg_val) ||
        !item->Get(context, value_key).ToLocal(&hash_val)) {
      return std::nullopt;
    }
    CHECK(alg_val->IsString());
    CHECK(hash_val->IsArrayBufferView());

    Utf8Value alg_utf8(env->isolate(), alg_val);
    std::string_view alg(*alg_utf8, alg_utf8.length());

    Digest digest;
    if (alg == "sha-256") {
      digest = Digest::SHA256;
    } else if (alg == "sha-384") {
      digest = Digest::SHA384;
    } else if (alg == "sha-512") {
      digest = Digest::SHA512;
    } else {
      // Per W3C WebTransport spec, unknown hash algorithms are ignored while
      // still keeping custom certificate verification enabled.
      continue;
    }

    ArrayBufferViewContents<uint8_t> view(hash_val);
    std::vector<uint8_t> bytes(view.data(), view.data() + view.length());

    result.hashes.push_back(ServerCertificateHash{digest, std::move(bytes)});
  }

  return result;
}

void SecureContext::Initialize(Environment* env, Local<Object> target) {
  Local<Context> context = env->context();
  SetConstructorFunction(context,
                         target,
                         "SecureContext",
                         GetConstructorTemplate(env),
                         SetConstructorFunctionFlag::NONE);

  SetMethodNoSideEffect(context,
                        target,
                        "getBundledRootCertificates",
                        GetBundledRootCertificates);
  SetMethodNoSideEffect(
      context, target, "getSystemCACertificates", GetSystemCACertificates);
  SetMethodNoSideEffect(
      context, target, "getExtraCACertificates", GetExtraCACertificates);
  SetMethod(context, target, "resetRootCertStore", ResetRootCertStore);
  SetMethodNoSideEffect(
      context, target, "getUserRootCertificates", GetUserRootCertificates);
  SetMethod(context,
            target,
            "startLoadingCertificatesOffThread",
            StartLoadingCertificatesOffThread);
  SetMethodNoSideEffect(context,
                        target,
                        "getCertificateCompressionAlgorithms",
                        GetCertificateCompressionAlgorithms);
}

void SecureContext::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);
  registry->Register(Init);
  registry->Register(SetKey);
  registry->Register(SetCert);
  registry->Register(AddCACert);
  registry->Register(UseOwnCA);
  registry->Register(AddCRL);
  registry->Register(AddRootCerts);
  registry->Register(SetAllowPartialTrustChain);
  registry->Register(SetCipherSuites);
  registry->Register(SetCiphers);
  registry->Register(SetSigalgs);
  registry->Register(SetECDHCurve);
  registry->Register(SetDHParam);
  registry->Register(SetMaxProto);
  registry->Register(SetMinProto);
  registry->Register(GetMaxProto);
  registry->Register(GetMinProto);
  registry->Register(SetOptions);
  registry->Register(SetSessionIdContext);
  registry->Register(SetSessionTimeout);
  registry->Register(SetCertificateCompression);
  registry->Register(Close);
  registry->Register(LoadPKCS12);
  registry->Register(SetTicketKeys);
  registry->Register(EnableTicketKeyCallback);
  registry->Register(GetTicketKeys);
  registry->Register(GetCertificate<true>);
  registry->Register(GetCertificate<false>);

  registry->Register(CtxGetter);

  registry->Register(GetBundledRootCertificates);
  registry->Register(GetSystemCACertificates);
  registry->Register(GetExtraCACertificates);
  registry->Register(ResetRootCertStore);
  registry->Register(GetUserRootCertificates);
  registry->Register(StartLoadingCertificatesOffThread);
  registry->Register(GetCertificateCompressionAlgorithms);
}

SecureContext::SecureContext(Environment* env, Local<Object> wrap)
    : BaseObject(env, wrap) {
  MakeWeak();
}

inline void SecureContext::Reset() {
  if (ctx_ != nullptr) {
    env()->external_memory_accounter()->Decrease(env()->isolate(),
                                                 kExternalSize);
  }
  ctx_.reset();
  cert_.reset();
  issuer_.reset();
  has_own_ca_ = false;
  has_own_crl_ = false;
#ifdef OPENSSL_IS_BORINGSSL
  own_crls_.reset();
#elif NCRYPTO_USE_OPENSSL_PROVIDER
  cert_store_generation_ = ++next_cert_store_generation;
  crl_store_.reset();
  crl_store_source_.reset();
#else
#error "Unsupported crypto backend"
#endif
}

SecureContext::~SecureContext() {
  Reset();
}

void SecureContext::New(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  new SecureContext(env, args.This());
}

void SecureContext::Init(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();

  CHECK_EQ(args.Length(), 3);
  CHECK(args[1]->IsInt32());
  CHECK(args[2]->IsInt32());

  int min_version = args[1].As<Int32>()->Value();
  int max_version = args[2].As<Int32>()->Value();
  const SSL_METHOD* method = TLS_method();

  if (max_version == 0)
    max_version = kMaxSupportedVersion;

  if (args[0]->IsString()) {
    Utf8Value sslmethod(env->isolate(), args[0]);

    // Note that SSLv2 and SSLv3 are disallowed but SSLv23_method and friends
    // are still accepted.  They are OpenSSL's way of saying that all known
    // protocols below TLS 1.3 are supported unless explicitly disabled (which
    // we do below for SSLv2 and SSLv3.)
    if (sslmethod == "SSLv2_method" ||
        sslmethod == "SSLv2_server_method" ||
        sslmethod == "SSLv2_client_method") {
      THROW_ERR_TLS_INVALID_PROTOCOL_METHOD(env, "SSLv2 methods disabled");
      return;
    } else if (sslmethod == "SSLv3_method" ||
               sslmethod == "SSLv3_server_method" ||
               sslmethod == "SSLv3_client_method") {
      THROW_ERR_TLS_INVALID_PROTOCOL_METHOD(env, "SSLv3 methods disabled");
      return;
    } else if (sslmethod == "SSLv23_method") {
      max_version = TLS1_2_VERSION;
    } else if (sslmethod == "SSLv23_server_method") {
      max_version = TLS1_2_VERSION;
      method = TLS_server_method();
    } else if (sslmethod == "SSLv23_client_method") {
      max_version = TLS1_2_VERSION;
      method = TLS_client_method();
    } else if (sslmethod == "TLS_method") {
      min_version = 0;
      max_version = kMaxSupportedVersion;
    } else if (sslmethod == "TLS_server_method") {
      min_version = 0;
      max_version = kMaxSupportedVersion;
      method = TLS_server_method();
    } else if (sslmethod == "TLS_client_method") {
      min_version = 0;
      max_version = kMaxSupportedVersion;
      method = TLS_client_method();
    } else if (sslmethod == "TLSv1_method") {
      min_version = TLS1_VERSION;
      max_version = TLS1_VERSION;
    } else if (sslmethod == "TLSv1_server_method") {
      min_version = TLS1_VERSION;
      max_version = TLS1_VERSION;
      method = TLS_server_method();
    } else if (sslmethod == "TLSv1_client_method") {
      min_version = TLS1_VERSION;
      max_version = TLS1_VERSION;
      method = TLS_client_method();
    } else if (sslmethod == "TLSv1_1_method") {
      min_version = TLS1_1_VERSION;
      max_version = TLS1_1_VERSION;
    } else if (sslmethod == "TLSv1_1_server_method") {
      min_version = TLS1_1_VERSION;
      max_version = TLS1_1_VERSION;
      method = TLS_server_method();
    } else if (sslmethod == "TLSv1_1_client_method") {
      min_version = TLS1_1_VERSION;
      max_version = TLS1_1_VERSION;
      method = TLS_client_method();
    } else if (sslmethod == "TLSv1_2_method") {
      min_version = TLS1_2_VERSION;
      max_version = TLS1_2_VERSION;
    } else if (sslmethod == "TLSv1_2_server_method") {
      min_version = TLS1_2_VERSION;
      max_version = TLS1_2_VERSION;
      method = TLS_server_method();
    } else if (sslmethod == "TLSv1_2_client_method") {
      min_version = TLS1_2_VERSION;
      max_version = TLS1_2_VERSION;
      method = TLS_client_method();
    } else {
      THROW_ERR_TLS_INVALID_PROTOCOL_METHOD(
          env, "Unknown method: %s", sslmethod);
      return;
    }
  }

  sc->ctx_.reset(method);
  if (!sc->ctx_) {
    return ThrowCryptoError(env, ERR_get_error(), "SSL_CTX_new");
  }
#ifndef OPENSSL_IS_BORINGSSL
  sc->cert_store_generation_ = ++next_cert_store_generation;
#endif

  env->external_memory_accounter()->Increase(env->isolate(), kExternalSize);
  SSL_CTX_set_app_data(sc->ctx_.get(), sc);
  InstallCertVerifyCallback(sc->ctx_.get());

  // OpenSSL populates cert_comp_prefs with all available algorithms by
  // default when compression libraries are linked. Clear them so that
  // certificate compression (RFC 8879) is always opt-in for now, via
  // the certificateCompression option.
#ifdef NODE_OPENSSL_HAS_CERT_COMP
  SSL_CTX_set1_cert_comp_preference(sc->ctx_.get(), nullptr, 0);
#endif

  // Disable SSLv2 in the case when method == TLS_method() and the
  // cipher list contains SSLv2 ciphers (not the default, should be rare.)
  // The bundled OpenSSL doesn't have SSLv2 support but the system OpenSSL may.
  // SSLv3 is disabled because it's susceptible to downgrade attacks (POODLE.)
  SSL_CTX_set_options(sc->ctx_.get(), SSL_OP_NO_SSLv2);
  SSL_CTX_set_options(sc->ctx_.get(), SSL_OP_NO_SSLv3);
#ifndef OPENSSL_IS_BORINGSSL
  SSL_CTX_set_options(sc->ctx_.get(), SSL_OP_ALLOW_CLIENT_RENEGOTIATION);
#endif

  // Enable automatic cert chaining. This is enabled by default in OpenSSL, but
  // disabled by default in BoringSSL. Enable it explicitly to make the
  // behavior match when Node is built with BoringSSL.
  SSL_CTX_clear_mode(sc->ctx_.get(), SSL_MODE_NO_AUTO_CHAIN);

  // SSL session cache configuration
  SSL_CTX_set_session_cache_mode(sc->ctx_.get(),
                                 SSL_SESS_CACHE_CLIENT |
                                 SSL_SESS_CACHE_SERVER |
                                 SSL_SESS_CACHE_NO_INTERNAL |
                                 SSL_SESS_CACHE_NO_AUTO_CLEAR);

  CHECK(SSL_CTX_set_min_proto_version(sc->ctx_.get(), min_version));
  CHECK(SSL_CTX_set_max_proto_version(sc->ctx_.get(), max_version));

  // The ticket key size changed after the original size was exposed in the
  // public API. To retain compatibility, install a callback which restores
  // the old algorithm.
  if (!ncrypto::CSPRNG(sc->ticket_key_name_, sizeof(sc->ticket_key_name_)) ||
      !ncrypto::CSPRNG(sc->ticket_key_hmac_, sizeof(sc->ticket_key_hmac_)) ||
      !ncrypto::CSPRNG(sc->ticket_key_aes_, sizeof(sc->ticket_key_aes_))) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Error generating ticket keys");
  }
#if NCRYPTO_USE_OPENSSL_PROVIDER
  SSL_CTX_set_tlsext_ticket_key_evp_cb(sc->ctx_.get(),
                                       TicketCompatibilityCallback);
#elif NCRYPTO_USE_BORINGSSL
  SSL_CTX_set_tlsext_ticket_key_cb(sc->ctx_.get(), TicketCompatibilityCallback);
#else
#error "Unsupported crypto backend"
#endif
}

SSLPointer SecureContext::CreateSSL() {
  return SSLPointer(SSL_new(ctx_.get()));
}

void SecureContext::SetNewSessionCallback(NewSessionCb cb) {
  SSL_CTX_sess_set_new_cb(ctx_.get(), cb);
}

void SecureContext::SetGetSessionCallback(GetSessionCb cb) {
  SSL_CTX_sess_set_get_cb(ctx_.get(), cb);
}

void SecureContext::SetSelectSNIContextCallback(SelectSNIContextCb cb) {
  SSL_CTX_set_tlsext_servername_callback(ctx_.get(), cb);
}

void SecureContext::SetKeylogCallback(KeylogCb cb) {
  SSL_CTX_set_keylog_callback(ctx_.get(), cb);
}

void SecureContext::SetKey(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_GE(args.Length(), 1);  // Private key argument is mandatory

  BIOPointer bio(LoadBIO(env, args[0]));
  if (!bio)
    return;

  ByteSource passphrase;
  if (args[1]->IsString())
    passphrase = ByteSource::FromString(env, args[1].As<String>());
  switch (UsePrivateKey(sc->ctx_.get(), bio, &passphrase)) {
    case PrivateKeyResult::kSuccess:
      break;
    case PrivateKeyResult::kParseError:
      return ThrowCryptoError(env, ERR_get_error(), "PEM_read_bio_PrivateKey");
    case PrivateKeyResult::kApplyError:
      return ThrowCryptoError(env, ERR_get_error(), "SSL_CTX_use_PrivateKey");
  }
}

void SecureContext::SetSigalgs(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();
  ClearErrorOnReturn clear_error_on_return;

  CHECK_EQ(args.Length(), 1);
  CHECK(args[0]->IsString());

  const Utf8Value sigalgs(env->isolate(), args[0]);

  if (!SSL_CTX_set1_sigalgs_list(sc->ctx_.get(), *sigalgs))
    return ThrowCryptoError(env, ERR_get_error());
}

Maybe<void> SecureContext::AddCert(Environment* env, BIOPointer&& bio) {
  ClearErrorOnReturn clear_error_on_return;
  // TODO(tniessen): this should be checked by the caller and not treated as ok
  if (!bio) return JustVoid();
  cert_.reset();
  issuer_.reset();

  // The SSL_CTX_use_certificate_chain call here is not from openssl, this is
  // the method implemented elsewhere in this file. The naming is a bit
  // confusing, unfortunately.
  if (SSL_CTX_use_certificate_chain(
          ctx_.get(), std::move(bio), &cert_, &issuer_) == 0) {
    ThrowCryptoError(env, ERR_get_error(), "SSL_CTX_use_certificate_chain");
    return Nothing<void>();
  }
  return JustVoid();
}

void SecureContext::SetCert(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_GE(args.Length(), 1);  // Certificate argument is mandatory

  BIOPointer bio(LoadBIO(env, args[0]));
  USE(sc->AddCert(env, std::move(bio)));
}

// NOLINTNEXTLINE(runtime/int)
void SecureContext::SetX509StoreFlag(unsigned long flags) {
  X509_STORE* cert_store = GetCertStoreOwnedByThisSecureContext();
  CHECK_EQ(1, X509_STORE_set_flags(cert_store, flags));
}

X509_STORE* SecureContext::GetCertStoreOwnedByThisSecureContext() {
#ifndef OPENSSL_IS_BORINGSSL
  // Callers modify the returned store.
  cert_store_generation_ = ++next_cert_store_generation;
#endif
  return GetOrCreateOwnedCertStore(env(), ctx_.get(), &own_cert_store_cache_);
}

#ifdef OPENSSL_IS_BORINGSSL
bool SecureContext::AddVerifyCRLs(SSL* ssl) const {
  auto* previous = GetVerifyCRLs(ssl);
  CRLStack crls(
      previous != nullptr
          ? sk_X509_CRL_deep_copy(previous, X509_CRL_dup_ref, X509_CRL_free)
          : sk_X509_CRL_new_null());
  if (!crls) return false;
  for (X509_CRL* crl : own_crls_.get()) {
    auto* entries = crls.get();
    if (std::any_of(begin(entries), end(entries), [crl](X509_CRL* entry) {
          return X509_CRL_match(crl, entry) == 0;
        })) {
      continue;
    }
    if (!bssl::PushToStack(crls.get(), bssl::UpRef(crl))) return false;
  }
  if (!SSL_set_ex_data(ssl, VerifyCRLsIndex(), crls.get())) return false;
  crls.release();
  sk_X509_CRL_pop_free(previous, X509_CRL_free);
  return true;
}

void SecureContext::ClearVerifyCRLs(SSL* ssl) {
  auto* previous = GetVerifyCRLs(ssl);
  if (previous == nullptr) return;
  CHECK_EQ(1, SSL_set_ex_data(ssl, VerifyCRLsIndex(), nullptr));
  sk_X509_CRL_pop_free(previous, X509_CRL_free);
}
#elif NCRYPTO_USE_OPENSSL_PROVIDER
namespace {
// X509_STORE_get0_objects() is deprecated in favor of
// X509_STORE_get1_objects(), which OpenSSL 3.3+ provides.

// Adds the certificates and CRLs of `src`, or only its CRLs, to `dst`.
bool CopyStoreObjects(X509_STORE* src, X509_STORE* dst, bool crls_only) {
#if OPENSSL_VERSION_PREREQ(3, 3)
  STACK_OF(X509_OBJECT)* objs = X509_STORE_get1_objects(src);
  if (objs == nullptr) return false;
#else
  if (X509_STORE_lock(src) != 1) return false;
  STACK_OF(X509_OBJECT)* objs = X509_STORE_get0_objects(src);
#endif
  bool ok = true;
  for (OPENSSL_SIZE_T i = 0; ok && i < sk_X509_OBJECT_num(objs); i++) {
    X509_OBJECT* obj = sk_X509_OBJECT_value(objs, i);
    switch (X509_OBJECT_get_type(obj)) {
      case X509_LU_X509:
        if (!crls_only)
          ok = X509_STORE_add_cert(dst, X509_OBJECT_get0_X509(obj)) == 1;
        break;
      case X509_LU_CRL:
        ok = X509_STORE_add_crl(dst, X509_OBJECT_get0_X509_CRL(obj)) == 1;
        break;
      default:
        break;
    }
  }
#if OPENSSL_VERSION_PREREQ(3, 3)
  sk_X509_OBJECT_pop_free(objs, X509_OBJECT_free);
#else
  X509_STORE_unlock(src);
#endif
  return ok;
}
}  // namespace

X509_STORE* SecureContext::GetStoreWithCRLs(X509_STORE* source,
                                            const SecureContext* trust) {
  if (crl_store_ && crl_store_source_.get() == source &&
      crl_store_source_generation_ == trust->cert_store_generation_ &&
      crl_store_generation_ == cert_store_generation_) {
    return crl_store_.get();
  }

  ncrypto::DeleteFnPtr<X509_STORE, X509_STORE_free> store(X509_STORE_new());
  X509_STORE* own = SSL_CTX_get_cert_store(ctx_.get());
  const unsigned long flags =  // NOLINT(runtime/int)
      X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL;
  if (!store || !CopyStoreObjects(source, store.get(), false) ||
      !CopyStoreObjects(own, store.get(), true) ||
      X509_STORE_set1_param(store.get(), X509_STORE_get0_param(source)) != 1 ||
      X509_STORE_set_flags(store.get(), flags) != 1) {
    return nullptr;
  }
  // Certificates that a store looks up on demand, such as the certificate
  // directory used with --use-openssl-ca, are not copied above.
  if (!trust->has_own_ca() && RootCertStoreUsesDefaultPaths(env()) &&
      X509_STORE_set_default_paths(store.get()) != 1) {
    return nullptr;
  }

  if (X509_STORE_up_ref(source) != 1) return nullptr;
  crl_store_source_.reset(source);
  crl_store_source_generation_ = trust->cert_store_generation_;
  crl_store_generation_ = cert_store_generation_;
  crl_store_ = std::move(store);
  return crl_store_.get();
}
#else
#error "Unsupported crypto backend"
#endif

void SecureContext::SetAllowPartialTrustChain(
    const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  sc->SetX509StoreFlag(X509_V_FLAG_PARTIAL_CHAIN);
}

void SecureContext::SetCACert(const BIOPointer& bio) {
  ClearErrorOnReturn clear_error_on_return;
#ifndef OPENSSL_IS_BORINGSSL
  cert_store_generation_ = ++next_cert_store_generation;
#endif
  AddCACertificates(env(), ctx_.get(), bio, &own_cert_store_cache_);
  has_own_ca_ = true;
}

void SecureContext::AddCACert(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_GE(args.Length(), 1);  // CA certificate argument is mandatory

  BIOPointer bio(LoadBIO(env, args[0]));
  sc->SetCACert(bio);
}

// Marks the context as having its own trust store even when no certificate
// has been added to it (i.e. an explicit empty `ca` list), so that it does not
// fall back to the trust store of the default context.
void SecureContext::UseOwnCA(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  sc->has_own_ca_ = true;
}

Maybe<void> SecureContext::SetCRL(Environment* env, const BIOPointer& bio) {
  ClearErrorOnReturn clear_error_on_return;
  // TODO(tniessen): this should be checked by the caller and not treated as ok
  if (!bio) return JustVoid();

  STACK_OF(X509_CRL)* crls = nullptr;
#ifdef OPENSSL_IS_BORINGSSL
  if (!own_crls_) own_crls_.reset(sk_X509_CRL_new_null());
  if (!own_crls_) {
    ThrowCryptoError(env, ERR_get_error(), "Failed to allocate CRL stack");
    return Nothing<void>();
  }
  crls = own_crls_.get();
#elif NCRYPTO_USE_OPENSSL_PROVIDER
  cert_store_generation_ = ++next_cert_store_generation;
#else
#error "Unsupported crypto backend"
#endif
  if (!crypto::AddCRL(env, ctx_.get(), bio, &own_cert_store_cache_, crls)) {
    THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to parse CRL");
    return Nothing<void>();
  }

  has_own_crl_ = true;
  return JustVoid();
}

void SecureContext::AddCRL(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_GE(args.Length(), 1);  // CRL argument is mandatory

  BIOPointer bio(LoadBIO(env, args[0]));
  USE(sc->SetCRL(env, bio));
}

void SecureContext::SetRootCerts() {
  ClearErrorOnReturn clear_error_on_return;
#ifdef OPENSSL_IS_BORINGSSL
  has_own_crl_ = false;
  own_crls_.reset();
  own_cert_store_cache_ = nullptr;
#elif NCRYPTO_USE_OPENSSL_PROVIDER
  cert_store_generation_ = ++next_cert_store_generation;
#else
#error "Unsupported crypto backend"
#endif
  UseDefaultRootCertStore(env(), ctx_.get());
}

void SecureContext::AddRootCerts(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  sc->SetRootCerts();
}

void SecureContext::SetCipherSuites(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();
  ClearErrorOnReturn clear_error_on_return;

  CHECK_EQ(args.Length(), 1);
  CHECK(args[0]->IsString());

  const Utf8Value ciphers(env->isolate(), args[0]);
  if (!sc->ctx_.setCipherSuites(*ciphers)) {
    return ThrowCryptoError(env, ERR_get_error(), "Failed to set ciphers");
  }
}

void SecureContext::SetCiphers(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();
  ClearErrorOnReturn clear_error_on_return;

  CHECK_EQ(args.Length(), 1);
  CHECK(args[0]->IsString());

  Utf8Value ciphers(env->isolate(), args[0]);
  if (!SSL_CTX_set_cipher_list(sc->ctx_.get(), *ciphers)) {
    unsigned long err = ERR_get_error();  // NOLINT(runtime/int)

    if (strlen(*ciphers) == 0 && ERR_GET_REASON(err) == SSL_R_NO_CIPHER_MATCH) {
      // TLS1.2 ciphers were deliberately cleared, so don't consider
      // SSL_R_NO_CIPHER_MATCH to be an error (this is how _set_cipher_suites()
      // works). If the user actually sets a value (like "no-such-cipher"), then
      // that's actually an error.
      return;
    }
    return ThrowCryptoError(env, err, "Failed to set ciphers");
  }
}

void SecureContext::SetECDHCurve(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();

  CHECK_GE(args.Length(), 1);  // ECDH curve name argument is mandatory
  CHECK(args[0]->IsString());

  Utf8Value curve(env->isolate(), args[0]);

  if (curve != "auto" && !SSL_CTX_set1_curves_list(sc->ctx_.get(), *curve)) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "Failed to set ECDH curve");
  }
}

void SecureContext::SetDHParam(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();
  ClearErrorOnReturn clear_error_on_return;

  CHECK_GE(args.Length(), 1);  // DH argument is mandatory

  // If the user specified "auto" for dhparams, the JavaScript layer will pass
  // true to this function instead of the original string. Any other string
  // value will be interpreted as custom DH parameters below.
  if (args[0]->IsTrue()) {
#ifdef SSL_CTX_set_dh_auto
    CHECK(SSL_CTX_set_dh_auto(sc->ctx_.get(), true));
    return;
#else
    return THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
        env, "Automatic DH parameter selection is not supported");
#endif
  }

  DHPointer dh;
  {
    BIOPointer bio(LoadBIO(env, args[0]));
    if (!bio)
      return;

#if NCRYPTO_USE_OPENSSL_PROVIDER
    EVPKeyPointer params(PEM_read_bio_Parameters(bio.get(), nullptr));
    if (params && params.isA(KeyAlgorithm::DH)) dh.reset(params.release());
#elif NCRYPTO_USE_BORINGSSL
    dh.reset(PEM_read_bio_DHparams(bio.get(), nullptr, nullptr, nullptr));
#else
#error "Unsupported crypto backend"
#endif
  }

  // Invalid dhparam is silently discarded and DHE is no longer used.
  // TODO(tniessen): don't silently discard invalid dhparam.
  // TODO(panva): In a semver-major, reject non-DH parameter PEMs instead of
  // silently treating them as absent.
  if (!dh)
    return;

  const int size = dh.getPrimeBits();
  if (size < 1024) {
    return THROW_ERR_INVALID_ARG_VALUE(
        env, "DH parameter is less than 1024 bits");
  } else if (size < 2048) {
    args.GetReturnValue().Set(FIXED_ONE_BYTE_STRING(
        env->isolate(), "DH parameter is less than 2048 bits"));
  }

#if NCRYPTO_USE_OPENSSL_PROVIDER
  EVPKeyPointer dh_pkey(dh.release());
  if (!SSL_CTX_set0_tmp_dh_pkey(sc->ctx_.get(), dh_pkey.get())) {
#elif NCRYPTO_USE_BORINGSSL
  if (!SSL_CTX_set_tmp_dh(sc->ctx_.get(), dh.get())) {
#else
#error "Unsupported crypto backend"
#endif
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Error setting temp DH parameter");
  }
#if !NCRYPTO_USE_BORINGSSL
  dh_pkey.release();
#endif
}

void SecureContext::SetMinProto(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_EQ(args.Length(), 1);
  CHECK(args[0]->IsInt32());

  int version = args[0].As<Int32>()->Value();

  CHECK(SSL_CTX_set_min_proto_version(sc->ctx_.get(), version));
}

void SecureContext::SetMaxProto(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_EQ(args.Length(), 1);
  CHECK(args[0]->IsInt32());

  int version = args[0].As<Int32>()->Value();

  CHECK(SSL_CTX_set_max_proto_version(sc->ctx_.get(), version));
}

void SecureContext::GetMinProto(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_EQ(args.Length(), 0);

  long version =  // NOLINT(runtime/int)
    SSL_CTX_get_min_proto_version(sc->ctx_.get());
  args.GetReturnValue().Set(static_cast<uint32_t>(version));
}

void SecureContext::GetMaxProto(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_EQ(args.Length(), 0);

  long version =  // NOLINT(runtime/int)
    SSL_CTX_get_max_proto_version(sc->ctx_.get());
  args.GetReturnValue().Set(static_cast<uint32_t>(version));
}

void SecureContext::SetOptions(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsNumber());

  int64_t val = args[0]->IntegerValue(env->context()).FromMaybe(0);

  SSL_CTX_set_options(sc->ctx_.get(),
                      static_cast<long>(val));  // NOLINT(runtime/int)
}

void SecureContext::SetSessionIdContext(
    const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();

  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());

  const Utf8Value sessionIdContext(env->isolate(), args[0]);
  const unsigned char* sid_ctx =
      reinterpret_cast<const unsigned char*>(*sessionIdContext);
  unsigned int sid_ctx_len = sessionIdContext.length();

  int ok = SSL_CTX_set_session_id_context(sc->ctx_.get(), sid_ctx, sid_ctx_len);
  if (ok == 1) {
    sc->session_id_context_.assign(*sessionIdContext, sid_ctx_len);
    return;
  }

  Local<String> message;

  auto bio = BIOPointer::NewMem();
  if (!bio) {
    message = FIXED_ONE_BYTE_STRING(env->isolate(),
                                    "SSL_CTX_set_session_id_context error");
  } else {
    ERR_print_errors(bio.get());
    BUF_MEM* mem = bio;
    message = OneByteString(env->isolate(), mem->data, mem->length);
  }

  env->isolate()->ThrowException(Exception::TypeError(message));
}

void SecureContext::SetSessionTimeout(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());

  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsInt32());

  int32_t sessionTimeout = args[0].As<Int32>()->Value();
  CHECK_GE(sessionTimeout, 0);
  SSL_CTX_set_timeout(sc->ctx_.get(), sessionTimeout);
}

void SecureContext::SetCertificateCompression(
    const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  Environment* env = sc->env();

  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsUint32());

  // Cert compression requires TLS 1.3:
  long max_proto =  // NOLINT(runtime/int)
      SSL_CTX_get_max_proto_version(sc->ctx_.get());
  if (max_proto != 0 && max_proto < TLS1_3_VERSION) {
    return THROW_ERR_INVALID_ARG_VALUE(
        env,
        "certificateCompression requires a TLS protocol range that includes "
        "TLSv1.3");
  }

#ifdef NODE_OPENSSL_HAS_CERT_COMP
  // JS packs (length | alg0<<8 | alg1<<16 | alg2<<24) into a single Uint32.
  // IDs match TLSEXT_comp_cert_zlib (1), _brotli (2), _zstd (3).
  uint32_t packed = args[0].As<v8::Uint32>()->Value();
  size_t len = packed & 0xff;

  // TLSEXT_comp_cert_limit is the limit for a zero-terminated algs array,
  // total number of available algs is one fewer.
  constexpr size_t kMaxCompAlgs = TLSEXT_comp_cert_limit - 1;
  if (len == 0 || len > kMaxCompAlgs) {
    return THROW_ERR_INVALID_ARG_VALUE(
        env,
        "certificateCompression must specify fewer than %d algorithms",
        static_cast<int>(kMaxCompAlgs));
  }

  int algs[kMaxCompAlgs];
  for (size_t i = 0; i < len; i++) {
    algs[i] = (packed >> (8 * (i + 1))) & 0xff;
  }
  if (!SSL_CTX_set1_cert_comp_preference(
          sc->ctx_.get(), algs, static_cast<size_t>(len))) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Failed to set certificate compression preference");
  }

  // Pre-compress the loaded certificate(s) for all supported algorithms.
  // Returns 0 when no certificate is loaded (e.g. client-only context) or
  // when compression did not reduce size - both are non-fatal.
  constexpr int kCompressAllAlgs = 0;
  SSL_CTX_compress_certs(sc->ctx_.get(), kCompressAllAlgs);

  // Store preferences for propagation during SNI context switches.
  memcpy(sc->cert_comp_prefs_, algs, sizeof(int) * len);
  sc->cert_comp_prefs_len_ = len;

  // Cache pre-compressed cert data for SNI context switches.
  // setSniContext uses SSL_use_certificate which doesn't carry comp_cert data,
  // so we extract it here and re-apply via SSL_set1_compressed_cert later.
  sc->compressed_certs_.clear();
  for (size_t i = 0; i < len; i++) {
    unsigned char* data = nullptr;
    size_t orig_len = 0;
    size_t comp_len =
        SSL_CTX_get1_compressed_cert(sc->ctx_.get(), algs[i], &data, &orig_len);
    ncrypto::DataPointer comp(data, comp_len);
    if (comp_len > 0 && data != nullptr) {
      sc->compressed_certs_.push_back(
          {algs[i],
           std::vector<unsigned char>(data, data + comp_len),
           orig_len});
    }
  }
#else
  return THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
      env, "Certificate compression is not supported by this OpenSSL build");
#endif
}

void SecureContext::GetCertificateCompressionAlgorithms(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  LocalVector<Value> algs(env->isolate());
#ifdef NODE_OPENSSL_HAS_CERT_COMP
  if (BIO_f_zlib() != nullptr) algs.push_back(env->zlib_string());
  if (BIO_f_brotli() != nullptr) algs.push_back(env->brotli_string());
  if (BIO_f_zstd() != nullptr) algs.push_back(env->zstd_string());
#endif
  args.GetReturnValue().Set(
      Array::New(env->isolate(), algs.data(), algs.size()));
}

void SecureContext::Close(const FunctionCallbackInfo<Value>& args) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  sc->Reset();
}

namespace {
// The historical error shape for the TLS `pfx` option: the OpenSSL reason
// string, except for OpenSSL's bare "unsupported" error, which on its own
// says nothing useful.
// TODO(@jasnell): Should this use ThrowCryptoError?
// NOLINTNEXTLINE(runtime/int) -- matches ERR_get_error()
void ThrowPFXError(Environment* env, unsigned long err) {
#ifndef OPENSSL_IS_BORINGSSL
  if (ERR_GET_REASON(err) == ERR_R_UNSUPPORTED) {
    return THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
        env, "Unsupported PKCS12 PFX data");
  }
#endif

  const char* str = ERR_reason_error_string(err);
  str = str != nullptr ? str : "Unknown error";
  env->ThrowError(str);
}
}  // namespace

// Takes .pfx or .p12 and password in string or buffer format
void SecureContext::LoadPKCS12(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, args.This());
  ClearErrorOnReturn clear_error_on_return;

  if (args.Length() < 1) {
    return THROW_ERR_MISSING_ARGS(env, "PFX certificate argument is mandatory");
  }

  BIOPointer in(LoadBIO(env, args[0]));
  if (!in) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Unable to load PFX certificate");
  }

  // PKCS12_parse() takes a NUL-terminated C string; a view is not one, so copy
  // the bytes out. A passphrase is optional; nullptr means none was given.
  std::vector<char> pass_storage;
  const char* pass = nullptr;
  if (args.Length() >= 2) {
    THROW_AND_RETURN_IF_NOT_BUFFER(env, args[1], "Pass phrase");
    Local<ArrayBufferView> abv = args[1].As<ArrayBufferView>();
    size_t passlen = abv->ByteLength();
    pass_storage.resize(passlen + 1);
    abv->CopyContents(pass_storage.data(), passlen);
    pass_storage[passlen] = '\0';
    pass = pass_storage.data();
  }

  // Free previous certs
  sc->issuer_.reset();
  sc->cert_.reset();

  auto parsed = ParsePKCS12Bundle(in, pass);
  if (!parsed) {
    // Every parse failure carries the OpenSSL error that caused it, which is
    // all this path needs: ThrowPFXError() derives the same message it always
    // has, the UNSUPPORTED_ALGORITHM case included.
    return ThrowPFXError(env, parsed.openssl_error.value_or(0));
  }

  // Unlike crypto.parsePKCS12(), TLS needs both halves of the pair.
  if (!parsed.value.key) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Unable to load private key from PFX data");
  }

  if (!parsed.value.cert) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env, "Unable to load certificate from PFX data");
  }

  const StackOfX509& extra_certs = parsed.value.ca;

  if (!SSL_CTX_use_certificate_chain(sc->ctx_.get(),
                                     std::move(parsed.value.cert),
                                     extra_certs.get(),
                                     &sc->cert_,
                                     &sc->issuer_)) {
    return ThrowPFXError(env, ERR_get_error());
  }

  if (!SSL_CTX_use_PrivateKey(sc->ctx_.get(), parsed.value.key.get())) {
    return ThrowPFXError(env, ERR_get_error());
  }

  // Add CA certs too
  for (OPENSSL_SIZE_T i = 0; i < sk_X509_num(extra_certs.get()); i++) {
    X509* ca = sk_X509_value(extra_certs.get(), i);

    X509_STORE_add_cert(sc->GetCertStoreOwnedByThisSecureContext(), ca);
    CHECK_EQ(1, SSL_CTX_add_client_CA(sc->ctx_.get(), ca));
  }
}

void SecureContext::GetTicketKeys(const FunctionCallbackInfo<Value>& args) {
  SecureContext* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());

  Local<Object> buff;
  if (!Buffer::New(wrap->env(), 48).ToLocal(&buff))
    return;

  memcpy(Buffer::Data(buff), wrap->ticket_key_name_, 16);
  memcpy(Buffer::Data(buff) + 16, wrap->ticket_key_hmac_, 16);
  memcpy(Buffer::Data(buff) + 32, wrap->ticket_key_aes_, 16);

  args.GetReturnValue().Set(buff);
}

void SecureContext::SetTicketKeys(const FunctionCallbackInfo<Value>& args) {
  SecureContext* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());

  CHECK_GE(args.Length(), 1);  // Ticket keys argument is mandatory
  CHECK(args[0]->IsArrayBufferView());
  ArrayBufferViewContents<char> buf(args[0].As<ArrayBufferView>());

  CHECK_EQ(buf.length(), 48);

  memcpy(wrap->ticket_key_name_, buf.data(), 16);
  memcpy(wrap->ticket_key_hmac_, buf.data() + 16, 16);
  memcpy(wrap->ticket_key_aes_, buf.data() + 32, 16);

  args.GetReturnValue().Set(true);
}

// Currently, EnableTicketKeyCallback and TicketKeyCallback are only present for
// the regression test in test/parallel/test-https-resume-after-renew.js.
void SecureContext::EnableTicketKeyCallback(
    const FunctionCallbackInfo<Value>& args) {
  SecureContext* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());

#if NCRYPTO_USE_OPENSSL_PROVIDER
  SSL_CTX_set_tlsext_ticket_key_evp_cb(wrap->ctx_.get(), TicketKeyCallback);
#elif NCRYPTO_USE_BORINGSSL
  SSL_CTX_set_tlsext_ticket_key_cb(wrap->ctx_.get(), TicketKeyCallback);
#else
#error "Unsupported crypto backend"
#endif
}

namespace {
#if NCRYPTO_USE_OPENSSL_PROVIDER
bool InitTicketHmac(EVP_MAC_CTX* hctx,
                    const unsigned char* key,
                    size_t key_len) {
  const char* md_name = EVP_MD_get0_name(Digest::SHA256);
  if (md_name == nullptr) return false;
  OSSL_PARAM params[] = {
      OSSL_PARAM_construct_utf8_string(
          OSSL_MAC_PARAM_DIGEST, const_cast<char*>(md_name), 0),
      OSSL_PARAM_construct_end(),
  };
  return EVP_MAC_init(hctx, key, key_len, params) == 1;
}
#elif NCRYPTO_USE_BORINGSSL
bool InitTicketHmac(HMAC_CTX* hctx, const unsigned char* key, size_t key_len) {
  return HMAC_Init_ex(hctx, key, key_len, Digest::SHA256, nullptr) == 1;
}
#else
#error "Unsupported crypto backend"
#endif
}  // namespace

int SecureContext::TicketKeyCallback(SSL* ssl,
                                     unsigned char* name,
                                     unsigned char* iv,
                                     EVP_CIPHER_CTX* ectx,
                                     TicketHmacCtx* hctx,
                                     int enc) {
  static const int kTicketPartSize = 16;

  SecureContext* sc = static_cast<SecureContext*>(
      SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));

  Environment* env = sc->env();
  HandleScope handle_scope(env->isolate());
  Context::Scope context_scope(env->context());

  Local<Value> argv[3];

  if (!Buffer::Copy(
          env,
          reinterpret_cast<char*>(name),
          kTicketPartSize).ToLocal(&argv[0]) ||
      !Buffer::Copy(
          env,
          reinterpret_cast<char*>(iv),
          kTicketPartSize).ToLocal(&argv[1])) {
    return -1;
  }

  argv[2] = Boolean::New(env->isolate(), enc != 0);

  Local<Value> ret;
  if (!node::MakeCallback(
          env->isolate(),
          sc->object(),
          env->ticketkeycallback_string(),
          arraysize(argv),
          argv,
          {0, 0}).ToLocal(&ret) ||
      !ret->IsArray()) {
    return -1;
  }
  Local<Array> arr = ret.As<Array>();

  Local<Value> val;
  if (!arr->Get(env->context(), kTicketKeyReturnIndex).ToLocal(&val) ||
      !val->IsInt32()) {
    return -1;
  }

  int r = val.As<Int32>()->Value();
  if (r < 0)
    return r;

  Local<Value> hmac;
  Local<Value> aes;

  if (!arr->Get(env->context(), kTicketKeyHMACIndex).ToLocal(&hmac) ||
      !arr->Get(env->context(), kTicketKeyAESIndex).ToLocal(&aes) ||
      Buffer::Length(aes) != kTicketPartSize) {
    return -1;
  }

  if (enc) {
    Local<Value> name_val;
    Local<Value> iv_val;
    if (!arr->Get(env->context(), kTicketKeyNameIndex).ToLocal(&name_val) ||
        !arr->Get(env->context(), kTicketKeyIVIndex).ToLocal(&iv_val) ||
        Buffer::Length(name_val) != kTicketPartSize ||
        Buffer::Length(iv_val) != kTicketPartSize) {
      return -1;
    }

    name_val.As<ArrayBufferView>()->CopyContents(name, kTicketPartSize);
    iv_val.As<ArrayBufferView>()->CopyContents(iv, kTicketPartSize);
  }

  ArrayBufferViewContents<unsigned char> hmac_buf(hmac);
  if (!InitTicketHmac(hctx, hmac_buf.data(), hmac_buf.length())) {
    return -1;
  }

  ArrayBufferViewContents<unsigned char> aes_key(aes.As<ArrayBufferView>());
  if (enc) {
    EVP_EncryptInit_ex(
        ectx, Cipher::AES_128_CBC(), nullptr, aes_key.data(), iv);
  } else {
    EVP_DecryptInit_ex(
        ectx, Cipher::AES_128_CBC(), nullptr, aes_key.data(), iv);
  }

  return r;
}

int SecureContext::TicketCompatibilityCallback(SSL* ssl,
                                               unsigned char* name,
                                               unsigned char* iv,
                                               EVP_CIPHER_CTX* ectx,
                                               TicketHmacCtx* hctx,
                                               int enc) {
  SecureContext* sc = static_cast<SecureContext*>(
      SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));

  if (enc) {
    memcpy(name, sc->ticket_key_name_, sizeof(sc->ticket_key_name_));
    if (!ncrypto::CSPRNG(iv, 16) ||
        EVP_EncryptInit_ex(
            ectx, Cipher::AES_128_CBC(), nullptr, sc->ticket_key_aes_, iv) <=
            0 ||
        !InitTicketHmac(
            hctx, sc->ticket_key_hmac_, sizeof(sc->ticket_key_hmac_))) {
      return -1;
    }
    return 1;
  }

  if (memcmp(name, sc->ticket_key_name_, sizeof(sc->ticket_key_name_)) != 0) {
    // The ticket key name does not match. Discard the ticket.
    return 0;
  }

  if (EVP_DecryptInit_ex(
          ectx, Cipher::AES_128_CBC(), nullptr, sc->ticket_key_aes_, iv) <= 0 ||
      !InitTicketHmac(
          hctx, sc->ticket_key_hmac_, sizeof(sc->ticket_key_hmac_))) {
    return -1;
  }
  return 1;
}

void SecureContext::CtxGetter(const FunctionCallbackInfo<Value>& info) {
  SecureContext* sc;
  ASSIGN_OR_RETURN_UNWRAP(&sc, info.This());
  Local<External> ext = External::New(
      info.GetIsolate(), sc->ctx_.get(), v8::kExternalPointerTypeTagDefault);
  info.GetReturnValue().Set(ext);
}

template <bool primary>
void SecureContext::GetCertificate(const FunctionCallbackInfo<Value>& args) {
  SecureContext* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  Environment* env = wrap->env();
  X509* cert;

  if (primary)
    cert = wrap->cert_.get();
  else
    cert = wrap->issuer_.get();
  if (cert == nullptr)
    return args.GetReturnValue().SetNull();

  int size = i2d_X509(cert, nullptr);
  if (size <= 0) [[unlikely]] {
    return ThrowCryptoError(
        env, ERR_get_error(), "Failed to encode certificate");
  }
  Local<Object> buff;
  if (!Buffer::New(env, size).ToLocal(&buff))
    return;
  unsigned char* serialized = reinterpret_cast<unsigned char*>(
      Buffer::Data(buff));
  CHECK_EQ(i2d_X509(cert, &serialized), size);

  args.GetReturnValue().Set(buff);
}

void SecureContext::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackFieldWithSize("ctx", ctx_ ? kSizeOf_SSL_CTX : 0);
  tracker->TrackFieldWithSize("cert", cert_ ? kSizeOf_X509 : 0);
  tracker->TrackFieldWithSize("issuer", issuer_ ? kSizeOf_X509 : 0);
}

// UseExtraCaCerts is called only once at the start of the Node.js process.
void UseExtraCaCerts(std::string_view file) {
  extra_root_certs_file = file;
}

NODE_EXTERN SSL_CTX* GetSSLCtx(Local<Context> context, Local<Value> value) {
  Environment* env = Environment::GetCurrent(context);
  if (env == nullptr) return nullptr;

  // TryCatchto swallow any exceptions from Get() (e.g. failing getters)
  v8::TryCatch try_catch(env->isolate());

  // Unwrap the .context property from the JS SecureContext wrapper
  // (as returned by tls.createSecureContext()).
  if (value->IsObject()) {
    Local<Value> inner;
    if (!value.As<v8::Object>()
             ->Get(context, FIXED_ONE_BYTE_STRING(env->isolate(), "context"))
             .ToLocal(&inner)) {
      return nullptr;
    }
    value = inner;
  }

  if (!SecureContext::HasInstance(env, value)) return nullptr;
  SecureContext* sc = BaseObject::FromJSObject<SecureContext>(value);
  if (sc == nullptr) return nullptr;
  return sc->ctx().get();
}

}  // namespace crypto
}  // namespace node
