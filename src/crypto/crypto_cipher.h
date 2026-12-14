#ifndef SRC_CRYPTO_CRYPTO_CIPHER_H_
#define SRC_CRYPTO_CRYPTO_CIPHER_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "crypto/crypto_keys.h"
#include "crypto/crypto_util.h"
#include "base_object.h"
#include "env.h"
#include "memory_tracker.h"
#include "v8-fast-api-calls.h"
#include "v8.h"

#include <climits>
#include <string>

namespace node {
namespace crypto {
struct CachedCipherEntry;

class CipherBase : public BaseObject {
 public:
  static void GetSSLCiphers(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetSSLGroups(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetCiphers(const v8::FunctionCallbackInfo<v8::Value>& args);

  static void Initialize(Environment* env, v8::Local<v8::Object> target);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(CipherBase)
  SET_SELF_SIZE(CipherBase)

  enum ModeFlags : uint16_t {
    kModeNone = 0,
    kModeAuthenticated = 1 << 0,
    kModeGcm = 1 << 1,
    kModeCcm = 1 << 2,
    kModeSiv = 1 << 3,
    kModeGcmSiv = 1 << 4,
    kModeCts = 1 << 5,
    kModeXts = 1 << 6,
    kModeWrap = 1 << 7,
    kModeChaCha20Poly1305 = 1 << 8,
    kModeOcb = 1 << 9,
    kModeOneShot = kModeSiv | kModeGcmSiv | kModeCts | kModeXts | kModeWrap,
  };

 protected:
  enum CipherKind {
    kCipher,
    kDecipher
  };
  enum UpdateResult {
    kSuccess,
    kErrorMessageSize,
    kErrorState,
    kNeedsSlowPath
  };
  enum AuthTagState {
    kAuthTagUnknown,
    kAuthTagSetByUser,
    kAuthTagComputed,
  };
  static const unsigned kNoAuthTagLength = static_cast<unsigned>(-1);
  static constexpr unsigned int kMaxSivAADComponents = 126;

  void CommonInit(v8::Local<v8::Value> cipher_name_val,
                  const CachedCipherEntry& entry,
                  const unsigned char* key,
                  int key_len,
                  const unsigned char* iv,
                  int iv_len,
                  unsigned int auth_tag_len,
                  const char* cts_mode,
                  const char* xts_standard);
  void InitIv(v8::Local<v8::Value> cipher_name_val,
              int32_t cipher_id,
              v8::Local<v8::Object> cipher_cache,
              const unsigned char* key,
              size_t key_len,
              const unsigned char* iv,
              size_t iv_len,
              unsigned int auth_tag_len,
              const char* cts_mode,
              const char* xts_standard);
  bool InitAuthenticated(v8::Local<v8::Value> cipher_name_val,
                         int iv_len,
                         unsigned int auth_tag_len);
  bool CheckCCMMessageLength(int message_len);
  UpdateResult Update(const char* data,
                      size_t len,
                      unsigned char* scratch,
                      size_t scratch_len,
                      std::unique_ptr<v8::BackingStore>* out,
                      int* out_len,
                      bool scratch_only = false);
  bool Final(unsigned char* scratch,
             size_t scratch_len,
             int* out_len);
  bool SetAutoPadding(bool auto_padding);

  inline bool IsAuthenticatedMode() const {
    return (mode_flags_ & kModeAuthenticated) != 0;
  }
  bool SetAAD(const unsigned char* data, size_t len, int plaintext_len);
  bool SetAuthTagValue(v8::Local<v8::Value> tag_val);
  bool SetAADValue(v8::Local<v8::Value> aad_val, int32_t plaintext_len);
  int32_t GetAuthTagToScratch();
  int32_t FinalToScratch();

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Update(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void UpdateSmall(const v8::FunctionCallbackInfo<v8::Value>& args);
  static int32_t FastUpdateSmall(
      v8::Local<v8::Object> receiver,
      v8::Local<v8::Value> data,
      // NOLINTNEXTLINE(runtime/references)
      v8::FastApiCallbackOptions& options);
  static void Final(const v8::FunctionCallbackInfo<v8::Value>& args);
  static int32_t FastFinal(
      v8::Local<v8::Object> receiver,
      // NOLINTNEXTLINE(runtime/references)
      v8::FastApiCallbackOptions& options);
  static void SetAutoPadding(const v8::FunctionCallbackInfo<v8::Value>& args);
  static bool FastSetAutoPadding(
      v8::Local<v8::Object> receiver,
      bool auto_padding,
      // NOLINTNEXTLINE(runtime/references)
      v8::FastApiCallbackOptions& options);

  static void GetAuthTag(const v8::FunctionCallbackInfo<v8::Value>& args);
  static int32_t FastGetAuthTag(
      v8::Local<v8::Object> receiver,
      // NOLINTNEXTLINE(runtime/references)
      v8::FastApiCallbackOptions& options);
  static void SetAuthTag(const v8::FunctionCallbackInfo<v8::Value>& args);
  static bool FastSetAuthTag(
      v8::Local<v8::Object> receiver,
      v8::Local<v8::Value> tag,
      // NOLINTNEXTLINE(runtime/references)
      v8::FastApiCallbackOptions& options);
  static void SetAAD(const v8::FunctionCallbackInfo<v8::Value>& args);
  static bool FastSetAAD(
      v8::Local<v8::Object> receiver,
      v8::Local<v8::Value> aad,
      int32_t plaintext_len,
      // NOLINTNEXTLINE(runtime/references)
      v8::FastApiCallbackOptions& options);

  static v8::CFunction fast_update_small_;
  static v8::CFunction fast_final_;
  static v8::CFunction fast_set_auto_padding_;
  static v8::CFunction fast_get_auth_tag_;
  static v8::CFunction fast_set_auth_tag_;
  static v8::CFunction fast_set_aad_;

  CipherBase(Environment* env, v8::Local<v8::Object> wrap, CipherKind kind);

 private:
  ncrypto::CipherCtxPointer ctx_;
  const CipherKind kind_;
  uint16_t mode_flags_;
  int block_size_;
  AuthTagState auth_tag_state_;
  unsigned int auth_tag_len_;
  char auth_tag_[ncrypto::Cipher::MAX_AUTH_TAG_LENGTH];
  bool pending_auth_failed_;
  bool has_one_shot_update_;
  bool auto_padding_;
  bool exact_block_sizing_;
  size_t pending_bytes_;
  unsigned int siv_aad_components_;
  int max_message_size_;
};

class PublicKeyCipher {
 public:
  using Cipher_t =
      ncrypto::DataPointer(const ncrypto::EVPKeyPointer&,
                           const ncrypto::Cipher::CipherParams& params,
                           const ncrypto::Buffer<const void>);

  enum Operation {
    kPublic,
    kPrivate
  };

  template <Cipher_t cipher>
  static bool Cipher(Environment* env,
                     const ncrypto::EVPKeyPointer& pkey,
                     int padding,
                     const ncrypto::Digest& digest,
                     const ncrypto::Digest& mgf1_digest,
                     const ArrayBufferOrViewContents<unsigned char>& oaep_label,
                     const ArrayBufferOrViewContents<unsigned char>& data,
                     std::unique_ptr<v8::BackingStore>* out);

  template <Operation operation, Cipher_t cipher>
  static void Cipher(const v8::FunctionCallbackInfo<v8::Value>& args);
};

enum WebCryptoCipherMode {
  kWebCryptoCipherEncrypt,
  kWebCryptoCipherDecrypt
};

enum class WebCryptoCipherStatus {
  OK,
  INVALID_KEY_TYPE,
  FAILED
};

inline bool TryGetIntCipherOutputLength(size_t input_len,
                                        size_t output_overhead,
                                        int* output_len) {
  static constexpr size_t kMaxLength = INT_MAX;
  if (output_overhead > kMaxLength ||
      input_len > kMaxLength - output_overhead) {
    return false;
  }
  *output_len = static_cast<int>(input_len + output_overhead);
  return true;
}

// CipherJob is a base implementation class for implementations of
// one-shot sync and async ciphers. It has been added primarily to
// support the AES and RSA ciphers underlying the WebCrypt API.
//
// See the crypto_aes and crypto_rsa headers for examples of how to
// use CipherJob.
template <typename CipherTraits>
class CipherJob final : public CryptoJob<CipherTraits> {
 public:
  using AdditionalParams = typename CipherTraits::AdditionalParameters;

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args) {
    Environment* env = Environment::GetCurrent(args);
    CHECK(args.IsConstructCall());

    CryptoJobMode mode = GetCryptoJobMode(args[0]);

    CHECK(args[1]->IsUint32());  // Cipher Mode
    auto cipher_mode =
        static_cast<WebCryptoCipherMode>(args[1].As<v8::Uint32>()->Value());

    CHECK(args[2]->IsObject());  // KeyObject
    KeyObjectHandle* key;
    ASSIGN_OR_RETURN_UNWRAP(&key, args[2]);
    CHECK_NOT_NULL(key);

    ArrayBufferOrViewContents<char> data(args[3]);  // data to operate on
    if (!data.CheckSizeInt32())
      return THROW_ERR_OUT_OF_RANGE(env, "data is too large");

    AdditionalParams params;
    if (CipherTraits::AdditionalConfig(mode, args, 4, cipher_mode, &params)
            .IsNothing()) {
      // The CipherTraits::AdditionalConfig is responsible for
      // calling an appropriate THROW_CRYPTO_* variant reporting
      // whatever error caused initialization to fail.
      return;
    }

    new CipherJob<CipherTraits>(
        env, args.This(), mode, key, cipher_mode, data, std::move(params));
  }

  static void Initialize(
      Environment* env,
      v8::Local<v8::Object> target) {
    CryptoJob<CipherTraits>::Initialize(New, env, target);
  }

  static void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
    CryptoJob<CipherTraits>::RegisterExternalReferences(New, registry);
  }

  CipherJob(Environment* env,
            v8::Local<v8::Object> object,
            CryptoJobMode mode,
            KeyObjectHandle* key,
            WebCryptoCipherMode cipher_mode,
            const ArrayBufferOrViewContents<char>& data,
            AdditionalParams&& params)
      : CryptoJob<CipherTraits>(env,
                                object,
                                AsyncWrap::PROVIDER_CIPHERREQUEST,
                                mode,
                                std::move(params)),
        key_(key->Data().addRef()),
        cipher_mode_(cipher_mode),
        in_(IsCryptoJobAsync(mode) ? data.ToCopy() : data.ToByteSource()) {}

  const KeyObjectData& key() const { return key_; }

  WebCryptoCipherMode cipher_mode() const { return cipher_mode_; }

  void DoThreadPoolWork() override {
    ncrypto::ClearErrorOnReturn clear_error_on_return;
    const WebCryptoCipherStatus status =
        CipherTraits::DoCipher(
            AsyncWrap::env(),
            key(),
            cipher_mode_,
            *CryptoJob<CipherTraits>::params(),
            in_,
            &out_);
    if (status == WebCryptoCipherStatus::OK) {
      // Success!
      return;
    }
    CryptoErrorStore* errors = CryptoJob<CipherTraits>::errors();
    errors->Capture();
    if (errors->Empty()) {
      switch (status) {
        case WebCryptoCipherStatus::OK:
          UNREACHABLE();
          break;
        case WebCryptoCipherStatus::INVALID_KEY_TYPE:
          errors->Insert(NodeCryptoError::INVALID_KEY_TYPE);
          break;
        case WebCryptoCipherStatus::FAILED:
          errors->Insert(NodeCryptoError::CIPHER_JOB_FAILED);
          break;
      }
    }
  }

  v8::Maybe<void> ToResult(v8::Local<v8::Value>* err,
                           v8::Local<v8::Value>* result) override {
    Environment* env = AsyncWrap::env();
    CryptoErrorStore* errors = CryptoJob<CipherTraits>::errors();

    if (errors->Empty()) {
      *err = v8::Undefined(env->isolate());
      *result = out_.ToArrayBuffer(env);
      if (result->IsEmpty()) {
        return v8::Nothing<void>();
      }
    } else {
      *result = v8::Undefined(env->isolate());
      if (!errors->ToException(env).ToLocal(err)) {
        return v8::Nothing<void>();
      }
    }
    CHECK(!result->IsEmpty());
    CHECK(!err->IsEmpty());
    return v8::JustVoid();
  }

  SET_SELF_SIZE(CipherJob)
  void MemoryInfo(MemoryTracker* tracker) const override {
    tracker->TraitTrackInline(in_, "in");
    tracker->TraitTrackInline(out_, "out");
    CryptoJob<CipherTraits>::MemoryInfo(tracker);
  }

 private:
  KeyObjectData key_;
  WebCryptoCipherMode cipher_mode_;
  ByteSource in_;
  ByteSource out_;
};

}  // namespace crypto
}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
#endif  // SRC_CRYPTO_CRYPTO_CIPHER_H_
