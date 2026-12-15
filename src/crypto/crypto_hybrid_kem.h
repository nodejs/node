#ifndef SRC_CRYPTO_CRYPTO_HYBRID_KEM_H_
#define SRC_CRYPTO_CRYPTO_HYBRID_KEM_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "ncrypto.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace node::crypto {

// Concrete PQ/T hybrid KEMs that combine ML-KEM with a traditional group
// using the C2PRI combiner:
// https://www.ietf.org/archive/id/draft-irtf-cfrg-concrete-hybrid-kems-04.html
// https://www.ietf.org/archive/id/draft-irtf-cfrg-hybrid-kems-12.html#section-5.5
//
// These are not the TLS hybrid groups that OpenSSL exposes as key types
// (X25519MLKEM768 and friends). Those concatenate the component shared
// secrets, while these hash them together with the traditional ciphertext,
// the traditional encapsulation key and a per-algorithm label, and derive
// both component keys from a single 32-byte seed.

enum class HybridKemGroup : uint8_t {
  kX25519,
  kP256,
  kP384,
};

class HybridKemAlgorithm final {
 public:
  static const HybridKemAlgorithm MLKEM768_P256;
  static const HybridKemAlgorithm MLKEM768_X25519;
  static const HybridKemAlgorithm MLKEM1024_P384;

  // Looks up an algorithm by its Web Crypto and JWK "alg" spelling, for
  // example "MLKEM768-X25519".
  static const HybridKemAlgorithm* FromName(std::string_view name);
  // Looks up an algorithm by its KeyObject asymmetricKeyType spelling, for
  // example "mlkem768-x25519".
  static const HybridKemAlgorithm* FromKeyTypeName(std::string_view name);

  // The 32-byte seed from which both component keys are derived.
  static constexpr size_t kSeedLength = 32;

  const char* name() const { return name_; }
  const char* key_type_name() const { return key_type_name_; }
  const ncrypto::KeyAlgorithm& pq_algorithm() const { return *pq_; }
  HybridKemGroup group() const { return group_; }
  size_t pq_encapsulation_key_length() const { return pq_ek_length_; }
  size_t pq_ciphertext_length() const { return pq_ct_length_; }
  size_t group_element_length() const { return group_element_length_; }
  size_t group_scalar_length() const { return group_scalar_length_; }
  size_t group_seed_length() const { return group_seed_length_; }
  std::string_view label() const { return label_; }

  size_t encapsulation_key_length() const {
    return pq_ek_length_ + group_element_length_;
  }
  size_t ciphertext_length() const {
    return pq_ct_length_ + group_element_length_;
  }
  static constexpr size_t shared_secret_length() { return 32; }

  // True when the backend provides the ML-KEM component and SHA-3.
  bool IsAvailable() const;

  constexpr HybridKemAlgorithm(const char* name,
                               const char* key_type_name,
                               const ncrypto::KeyAlgorithm* pq,
                               HybridKemGroup group,
                               size_t pq_ek_length,
                               size_t pq_ct_length,
                               size_t group_element_length,
                               size_t group_scalar_length,
                               size_t group_seed_length,
                               std::string_view label)
      : name_(name),
        key_type_name_(key_type_name),
        pq_(pq),
        group_(group),
        pq_ek_length_(pq_ek_length),
        pq_ct_length_(pq_ct_length),
        group_element_length_(group_element_length),
        group_scalar_length_(group_scalar_length),
        group_seed_length_(group_seed_length),
        label_(label) {}

 private:
  const char* name_;
  const char* key_type_name_;
  const ncrypto::KeyAlgorithm* pq_;
  HybridKemGroup group_;
  size_t pq_ek_length_;
  size_t pq_ct_length_;
  size_t group_element_length_;
  size_t group_scalar_length_;
  size_t group_seed_length_;
  std::string_view label_;
};

// An immutable hybrid KEM key. A private key always carries its 32-byte seed
// together with the expanded component keys; a public key only carries the
// component public keys. Instances can safely be shared among threads.
class HybridKemKey final {
 public:
  using Buffer = ncrypto::Buffer<const unsigned char>;

  // Derives a private key from a 32-byte seed (DeriveKeyPair).
  static std::unique_ptr<HybridKemKey> FromSeed(
      const HybridKemAlgorithm& algorithm, const Buffer& seed);
  // Imports a public key from its concatenated encapsulation key.
  static std::unique_ptr<HybridKemKey> FromPublicKey(
      const HybridKemAlgorithm& algorithm, const Buffer& encapsulation_key);
  // Generates a fresh private key from a random seed.
  static std::unique_ptr<HybridKemKey> Generate(
      const HybridKemAlgorithm& algorithm);

  const HybridKemAlgorithm& algorithm() const { return algorithm_; }
  bool has_seed() const { return static_cast<bool>(seed_); }
  // Only valid when has_seed() is true.
  Buffer seed() const;
  // The concatenated encapsulation key, ek_PQ || ek_T.
  Buffer public_key() const;

  std::optional<ncrypto::KEM::EncapsulateResult> Encapsulate() const;
  // Requires has_seed(). Returns an empty pointer on failure.
  ncrypto::DataPointer Decapsulate(const Buffer& ciphertext) const;

  // Compares the algorithms and public keys.
  bool PublicKeyEquals(const HybridKemKey& other) const;
  // Compares the algorithms, public keys and seeds. Both keys must carry a
  // seed.
  bool PrivateKeyEquals(const HybridKemKey& other) const;

  size_t SizeInBytes() const;

  HybridKemKey(const HybridKemAlgorithm& algorithm,
               ncrypto::EVPKeyPointer&& pq_key,
               ncrypto::EVPKeyPointer&& group_key,
               ncrypto::DataPointer&& public_key,
               ncrypto::DataPointer&& seed);
  HybridKemKey(const HybridKemKey&) = delete;
  HybridKemKey& operator=(const HybridKemKey&) = delete;

 private:
  Buffer group_public_key() const;

  const HybridKemAlgorithm& algorithm_;
  const ncrypto::EVPKeyPointer pq_key_;
  const ncrypto::EVPKeyPointer group_key_;
  const ncrypto::DataPointer public_key_;
  const ncrypto::DataPointer seed_;
};

}  // namespace node::crypto

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
#endif  // SRC_CRYPTO_CRYPTO_HYBRID_KEM_H_
