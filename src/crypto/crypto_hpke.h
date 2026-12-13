#ifndef SRC_CRYPTO_CRYPTO_HPKE_H_
#define SRC_CRYPTO_CRYPTO_HPKE_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "base_object.h"
#include "crypto/crypto_keys.h"
#include "crypto/crypto_util.h"
#include "env.h"
#include "memory_tracker.h"
#include "ncrypto.h"
#include "node_external_reference.h"

#include <cstdint>
#include <optional>

namespace node::crypto {

// Hybrid Public Key Encryption (HPKE).
//
// This implements the base and PSK modes of
// https://www.ietf.org/archive/id/draft-ietf-hpke-hpke-06.html together with
// the post-quantum and PQ/T hybrid KEMs of
// https://www.ietf.org/archive/id/draft-ietf-hpke-pq-05.html. The
// authenticated modes (mode_auth and mode_auth_psk) are intentionally not
// supported.

struct HpkeKem;
struct HpkeKdf;
struct HpkeAead;

enum class HpkeMode : uint8_t {
  kBase = 0x00,
  kPsk = 0x01,
};

// A KEM, KDF and AEAD combination supported by the backend.
class HpkeSuite final {
 public:
  // Returns std::nullopt if any of the identifiers is unknown or if the
  // backend does not support the algorithm.
  static std::optional<HpkeSuite> Find(uint32_t kem_id,
                                       uint32_t kdf_id,
                                       uint32_t aead_id);

  const HpkeKem& kem() const { return *kem_; }
  const HpkeKdf& kdf() const { return *kdf_; }
  const HpkeAead& aead() const { return *aead_; }

  // True when the AEAD is the export-only AEAD (0xFFFF).
  bool is_export_only() const;
  size_t encapsulated_key_length() const;
  // The largest exported secret length that Export() accepts.
  size_t max_export_length() const;

  // Returns true if the key can be used as a recipient key for this suite's
  // KEM. Private keys are accepted wherever public keys are.
  bool IsCompatibleKey(const KeyObjectData& key) const;

 private:
  HpkeSuite(const HpkeKem* kem, const HpkeKdf* kdf, const HpkeAead* aead)
      : kem_(kem), kdf_(kdf), aead_(aead) {}

  const HpkeKem* kem_;
  const HpkeKdf* kdf_;
  const HpkeAead* aead_;
};

// The optional key schedule inputs. psk and psk_id must either both be empty
// (mode_base) or both be non-empty (mode_psk).
struct HpkeSetupInputs final {
  ncrypto::Buffer<const unsigned char> info;
  ncrypto::Buffer<const unsigned char> psk;
  ncrypto::Buffer<const unsigned char> psk_id;
};

enum class HpkeSetupInputsError : uint8_t {
  kNone,
  kInconsistentPsk,
  kPskTooShort,
  kInputTooLong,
};

// Implements VerifyPSKInputs() along with the length limits imposed on the key
// schedule inputs.
HpkeSetupInputsError ValidateHpkeSetupInputs(const HpkeSetupInputs& inputs);

// An HPKE encryption context. Instances are not thread-safe.
class HpkeContext final {
 public:
  enum class Role : uint8_t { kSender, kRecipient };

  struct SenderSetup;

  // SetupBaseS() and SetupPSKS(). The recipient key must be compatible with
  // the suite and the inputs must be valid. Returns std::nullopt if
  // encapsulation or the key schedule fails.
  static std::optional<SenderSetup> SetupSender(
      const HpkeSuite& suite,
      const KeyObjectData& recipient_key,
      const HpkeSetupInputs& inputs);

  // SetupBaseR() and SetupPSKR(). The recipient key must be a compatible
  // private key and the inputs must be valid. Returns std::nullopt if
  // decapsulation or the key schedule fails.
  static std::optional<HpkeContext> SetupRecipient(
      const HpkeSuite& suite,
      const KeyObjectData& recipient_key,
      const ncrypto::Buffer<const unsigned char>& enc,
      const HpkeSetupInputs& inputs);

  const HpkeSuite& suite() const { return suite_; }
  Role role() const { return role_; }

  // True once the sequence number can no longer be incremented, after which
  // Seal() and Open() fail.
  bool message_limit_reached() const;

  // Seal() and Open() must not be called for export-only suites, nor in the
  // wrong role. The sequence number only advances when the operation
  // succeeds. An engaged result holding an empty pointer is a successful
  // operation with empty output.
  std::optional<ncrypto::DataPointer> Seal(
      const ncrypto::Buffer<const unsigned char>& aad,
      const ncrypto::Buffer<const unsigned char>& plaintext);
  std::optional<ncrypto::DataPointer> Open(
      const ncrypto::Buffer<const unsigned char>& aad,
      const ncrypto::Buffer<const unsigned char>& ciphertext);

  // The length must be between 1 and suite().max_export_length().
  ncrypto::DataPointer Export(
      const ncrypto::Buffer<const unsigned char>& exporter_context,
      size_t length) const;

  size_t SizeInBytes() const;

  HpkeContext(HpkeContext&&) noexcept = default;
  HpkeContext& operator=(HpkeContext&&) noexcept = default;
  HpkeContext(const HpkeContext&) = delete;
  HpkeContext& operator=(const HpkeContext&) = delete;

 private:
  HpkeContext(const HpkeSuite& suite,
              Role role,
              ncrypto::DataPointer&& key,
              ncrypto::DataPointer&& base_nonce,
              ncrypto::DataPointer&& exporter_secret);

  static std::optional<HpkeContext> KeySchedule(
      const HpkeSuite& suite,
      Role role,
      const ncrypto::Buffer<const unsigned char>& shared_secret,
      const HpkeSetupInputs& inputs);

  void ComputeNonce(unsigned char* nonce) const;

  HpkeSuite suite_;
  Role role_;
  ncrypto::DataPointer key_;
  ncrypto::DataPointer base_nonce_;
  ncrypto::DataPointer exporter_secret_;
  // TODO(jasnell): Consider exposing manual control over the sequence number
  // (for example to allow decrypting messages that arrive out of order, as
  // discussed in draft-ietf-hpke-hpke-06, Section 9.7). Doing so safely
  // requires the API to prevent nonce reuse on the sender side.
  uint64_t seq_ = 0;
};

struct HpkeContext::SenderSetup final {
  ncrypto::DataPointer enc;
  HpkeContext context;
};

// Returns the KEM, or nullptr if the identifier is unknown or the backend does
// not support the KEM.
const HpkeKem* FindHpkeKem(uint32_t kem_id);
// Nsk, the length of a serialized private key, which is also the minimum
// length of the DeriveKeyPair() input keying material.
size_t HpkeKemPrivateKeyLength(const HpkeKem& kem);

// DeriveKeyPair(). Returns the private key, or an empty KeyObjectData if
// derivation fails.
KeyObjectData HpkeDeriveKeyPair(
    const HpkeKem& kem, const ncrypto::Buffer<const unsigned char>& ikm);

// The JavaScript binding of HpkeContext.
class HpkeContextHandle final : public BaseObject {
 public:
  static void Initialize(Environment* env, v8::Local<v8::Object> target);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(HpkeContextHandle)
  SET_SELF_SIZE(HpkeContextHandle)

 private:
  HpkeContextHandle(Environment* env, v8::Local<v8::Object> wrap);

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetupSender(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void SetupRecipient(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Seal(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Open(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Export(const v8::FunctionCallbackInfo<v8::Value>& args);

  std::optional<HpkeContext> context_;
};

enum class HpkeOperation : uint8_t { kSeal, kOpen };

// The configuration of the single-shot Seal() and Open() jobs.
struct HpkeConfig final : public MemoryRetainer {
  HpkeOperation operation = HpkeOperation::kSeal;
  std::optional<HpkeSuite> suite;
  KeyObjectData key;
  ByteSource enc;
  ByteSource info;
  ByteSource psk;
  ByteSource psk_id;
  ByteSource aad;
  ByteSource input;

  HpkeConfig() = default;
  explicit HpkeConfig(HpkeConfig&& other) noexcept;
  HpkeConfig& operator=(HpkeConfig&& other) noexcept;

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(HpkeConfig)
  SET_SELF_SIZE(HpkeConfig)
};

template <HpkeOperation Operation>
struct HpkeTraits final {
  using AdditionalParameters = HpkeConfig;
  static constexpr const char* JobName =
      Operation == HpkeOperation::kSeal ? "HpkeSealJob" : "HpkeOpenJob";
  static constexpr AsyncWrap::ProviderType Provider =
      AsyncWrap::PROVIDER_CIPHERREQUEST;

  static v8::Maybe<void> AdditionalConfig(
      CryptoJobMode mode,
      const v8::FunctionCallbackInfo<v8::Value>& args,
      unsigned int offset,
      HpkeConfig* params);

  static bool DeriveBits(Environment* env,
                         const HpkeConfig& params,
                         ByteSource* out,
                         CryptoJobMode mode,
                         CryptoErrorStore* errors);

  static v8::MaybeLocal<v8::Value> EncodeOutput(Environment* env,
                                                const HpkeConfig& params,
                                                ByteSource* out);
};

using HpkeSealJob = DeriveBitsJob<HpkeTraits<HpkeOperation::kSeal>>;
using HpkeOpenJob = DeriveBitsJob<HpkeTraits<HpkeOperation::kOpen>>;

namespace HPKE {
void Initialize(Environment* env, v8::Local<v8::Object> target);
void RegisterExternalReferences(ExternalReferenceRegistry* registry);
}  // namespace HPKE

}  // namespace node::crypto

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
#endif  // SRC_CRYPTO_CRYPTO_HPKE_H_
