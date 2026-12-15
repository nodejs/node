#include "crypto/crypto_hpke.h"
#include "async_wrap-inl.h"
#include "base_object-inl.h"
#include "crypto/crypto_hybrid_kem.h"
#include "crypto/crypto_keys.h"
#include "crypto/crypto_turboshake.h"
#include "crypto/crypto_util.h"
#include "env-inl.h"
#include "memory_tracker-inl.h"
#include "node_buffer.h"
#include "threadpoolwork-inl.h"
#include "v8.h"

#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/obj_mac.h>

#include <array>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string_view>

namespace node {

using ncrypto::BignumPointer;
using ncrypto::Cipher;
using ncrypto::CipherCtxPointer;
using ncrypto::ClearErrorOnReturn;
using ncrypto::DataPointer;
using ncrypto::DHPointer;
using ncrypto::Digest;
using ncrypto::Ec;
using ncrypto::ECKeyPointer;
using ncrypto::ECPointPointer;
using ncrypto::EVPKeyPointer;
using ncrypto::HMACCtxPointer;
using ncrypto::KeyAlgorithm;
using v8::Array;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::Isolate;
using v8::Local;
using v8::Maybe;
using v8::MaybeLocal;
using v8::Nothing;
using v8::Object;
using v8::Uint8Array;
using v8::Value;

namespace crypto {

using Bytes = ncrypto::Buffer<const unsigned char>;

enum class HpkeKemKind : uint8_t { kDhkem, kMlKem, kHybrid };
enum class HpkeKdfKind : uint8_t { kHkdf, kShake, kTurboShake };

// KDF identifiers and parameters from draft-ietf-hpke-hpke-06, Section 7.2.
// HKDF is a two-stage KDF, while SHAKE and TurboSHAKE are one-stage KDFs.
struct HpkeKdf final {
  uint16_t id;
  HpkeKdfKind kind;
  size_t nh;
  // The digest for HKDF and SHAKE.
  const char* digest_name;
};

// AEAD identifiers and parameters from draft-ietf-hpke-hpke-06, Section 7.3.
struct HpkeAead final {
  uint16_t id;
  size_t nk;
  // nullptr for the export-only AEAD.
  const char* cipher_name;
};

// KEM identifiers and parameters from draft-ietf-hpke-hpke-06, Section 7.1,
// and draft-ietf-hpke-pq-05, Section 3.
struct HpkeKem final {
  uint16_t id;
  HpkeKemKind kind;
  size_t n_secret;
  size_t n_enc;
  size_t n_pk;
  size_t n_sk;
  // The KDF used internally by DHKEM.
  const HpkeKdf* kdf;
  // The curve of a NIST curve DHKEM, otherwise NID_undef.
  int curve_nid;
  // The key type of an X25519/X448 DHKEM or of an ML-KEM KEM.
  const KeyAlgorithm* algorithm;
  const HybridKemAlgorithm* hybrid;
  // The bitmask that DHKEM DeriveKeyPair() applies to NIST curve candidates.
  uint8_t bitmask;
};

namespace {

constexpr std::string_view kHpkeVersion = "HPKE-v1";
constexpr size_t kAeadNonceLength = 12;
constexpr size_t kAeadTagLength = 16;
constexpr size_t kMaxSetupInputLength = 0xFFFF;
constexpr size_t kMinPskLength = 32;
constexpr size_t kMaxNh = 64;
constexpr uint16_t kExportOnlyAeadId = 0xFFFF;
constexpr uint8_t kTurboShakeDomainSeparation = 0x1F;
constexpr unsigned char kUncompressedPointPrefix = 0x04;

constexpr HpkeKdf kHkdfSha256{0x0001, HpkeKdfKind::kHkdf, 32, "SHA256"};
constexpr HpkeKdf kHkdfSha384{0x0002, HpkeKdfKind::kHkdf, 48, "SHA384"};
constexpr HpkeKdf kHkdfSha512{0x0003, HpkeKdfKind::kHkdf, 64, "SHA512"};
constexpr HpkeKdf kShake128{0x0010, HpkeKdfKind::kShake, 32, "SHAKE128"};
constexpr HpkeKdf kShake256{0x0011, HpkeKdfKind::kShake, 64, "SHAKE256"};
constexpr HpkeKdf kTurboShake128{0x0012, HpkeKdfKind::kTurboShake, 32, nullptr};
constexpr HpkeKdf kTurboShake256{0x0013, HpkeKdfKind::kTurboShake, 64, nullptr};

constexpr const HpkeKdf* kKdfs[] = {
    &kHkdfSha256,
    &kHkdfSha384,
    &kHkdfSha512,
    &kShake128,
    &kShake256,
    &kTurboShake128,
    &kTurboShake256,
};

constexpr HpkeAead kAes128Gcm{0x0001, 16, "aes-128-gcm"};
constexpr HpkeAead kAes256Gcm{0x0002, 32, "aes-256-gcm"};
constexpr HpkeAead kChaCha20Poly1305{0x0003, 32, "chacha20-poly1305"};
constexpr HpkeAead kExportOnly{kExportOnlyAeadId, 0, nullptr};

constexpr const HpkeAead* kAeads[] = {
    &kAes128Gcm,
    &kAes256Gcm,
    &kChaCha20Poly1305,
    &kExportOnly,
};

// DHKEM over a NIST curve. Nenc == Npk.
HpkeKem EcDhkem(uint16_t id,
                size_t n_secret,
                size_t n_pk,
                size_t n_sk,
                const HpkeKdf* kdf,
                int curve_nid,
                uint8_t bitmask) {
  return {id,
          HpkeKemKind::kDhkem,
          n_secret,
          n_pk,
          n_pk,
          n_sk,
          kdf,
          curve_nid,
          nullptr,
          nullptr,
          bitmask};
}

// DHKEM over X25519 or X448. Nenc == Npk == Nsk.
HpkeKem XDhkem(uint16_t id,
               size_t n_secret,
               size_t n_pk,
               const HpkeKdf* kdf,
               const KeyAlgorithm* algorithm) {
  return {id,
          HpkeKemKind::kDhkem,
          n_secret,
          n_pk,
          n_pk,
          n_pk,
          kdf,
          NID_undef,
          algorithm,
          nullptr,
          0};
}

HpkeKem MlKem(uint16_t id,
              size_t n_enc,
              size_t n_pk,
              const KeyAlgorithm* algorithm) {
  return {id,
          HpkeKemKind::kMlKem,
          32,
          n_enc,
          n_pk,
          64,
          nullptr,
          NID_undef,
          algorithm,
          nullptr,
          0};
}

HpkeKem Hybrid(uint16_t id,
               size_t n_enc,
               size_t n_pk,
               const HybridKemAlgorithm* algorithm) {
  return {id,
          HpkeKemKind::kHybrid,
          32,
          n_enc,
          n_pk,
          HybridKemAlgorithm::kSeedLength,
          nullptr,
          NID_undef,
          nullptr,
          algorithm,
          0};
}

// ML-KEM has Nsecret == 32 and Nsk == 64 (the seed). The hybrid KEMs have
// Nsecret == 32 and Nsk == 32 (the seed).
const HpkeKem kKems[] = {
    EcDhkem(0x0010, 32, 65, 32, &kHkdfSha256, NID_X9_62_prime256v1, 0xFF),
    EcDhkem(0x0011, 48, 97, 48, &kHkdfSha384, NID_secp384r1, 0xFF),
    EcDhkem(0x0012, 64, 133, 66, &kHkdfSha512, NID_secp521r1, 0x01),
    XDhkem(0x0020, 32, 32, &kHkdfSha256, &KeyAlgorithm::X25519),
    XDhkem(0x0021, 64, 56, &kHkdfSha512, &KeyAlgorithm::X448),
    MlKem(0x0040, 768, 800, &KeyAlgorithm::ML_KEM_512),
    MlKem(0x0041, 1088, 1184, &KeyAlgorithm::ML_KEM_768),
    MlKem(0x0042, 1568, 1568, &KeyAlgorithm::ML_KEM_1024),
    Hybrid(0x0050, 1153, 1249, &HybridKemAlgorithm::MLKEM768_P256),
    Hybrid(0x0051, 1665, 1665, &HybridKemAlgorithm::MLKEM1024_P384),
    Hybrid(0x647A, 1120, 1216, &HybridKemAlgorithm::MLKEM768_X25519),
};

Bytes ToBytes(std::string_view value) {
  return {reinterpret_cast<const unsigned char*>(value.data()), value.size()};
}

Bytes View(const DataPointer& data) {
  return {data.get<const unsigned char>(), data.size()};
}

template <size_t N>
Bytes View(const std::array<unsigned char, N>& data) {
  return {data.data(), N};
}

Bytes View(const ArrayBufferOrViewContents<unsigned char>& data) {
  return {data.data(), data.size()};
}

Bytes Slice(const Bytes& data, size_t offset, size_t length) {
  CHECK_LE(offset, data.len);
  CHECK_LE(length, data.len - offset);
  return {data.data + offset, length};
}

// I2OSP(value, 2).
std::array<unsigned char, 2> I2OSP2(size_t value) {
  CHECK_LE(value, 0xFFFF);
  return {static_cast<unsigned char>(value >> 8),
          static_cast<unsigned char>(value & 0xFF)};
}

// Concatenates the parts into a new buffer. The result is never empty since
// callers always include at least one non-empty part.
DataPointer Concat(std::initializer_list<Bytes> parts) {
  size_t length = 0;
  for (const auto& part : parts) length += part.len;
  CHECK_GT(length, 0);
  auto out = DataPointer::Alloc(length);
  if (!out) return {};
  auto* dest = out.get<unsigned char>();
  for (const auto& part : parts) {
    if (part.len != 0) memcpy(dest, part.data, part.len);
    dest += part.len;
  }
  return out;
}

DataPointer Copy(const Bytes& data) {
  if (data.len == 0) return {};
  return DataPointer::Copy({data.data, data.len});
}

bool IsAllZero(const DataPointer& data) {
  unsigned char acc = 0;
  const auto* bytes = data.get<const unsigned char>();
  for (size_t i = 0; i < data.size(); i++) acc |= bytes[i];
  return acc == 0;
}

// "KEM" || I2OSP(kem_id, 2)
std::array<unsigned char, 5> KemSuiteId(const HpkeKem& kem) {
  auto id = I2OSP2(kem.id);
  return {'K', 'E', 'M', id[0], id[1]};
}

// "HPKE" || I2OSP(kem_id, 2) || I2OSP(kdf_id, 2) || I2OSP(aead_id, 2)
std::array<unsigned char, 10> HpkeSuiteId(const HpkeSuite& suite) {
  auto kem = I2OSP2(suite.kem().id);
  auto kdf = I2OSP2(suite.kdf().id);
  auto aead = I2OSP2(suite.aead().id);
  return {'H', 'P', 'K', 'E', kem[0], kem[1], kdf[0], kdf[1], aead[0], aead[1]};
}

bool IsAvailable(const HpkeKdf& kdf) {
  if (kdf.kind == HpkeKdfKind::kTurboShake) return true;
  return IsDigestAvailable(kdf.digest_name);
}

bool IsAvailable(const HpkeAead& aead) {
  if (aead.cipher_name == nullptr) return true;
  return IsCipherAvailable(aead.cipher_name);
}

bool IsAvailable(const HpkeKem& kem) {
  switch (kem.kind) {
    case HpkeKemKind::kDhkem:
      return (kem.algorithm == nullptr || kem.algorithm->isAvailable()) &&
             IsAvailable(*kem.kdf);
    case HpkeKemKind::kMlKem:
      return kem.algorithm->isAvailable() && IsAvailable(kShake256);
    case HpkeKemKind::kHybrid:
      return kem.hybrid->IsAvailable();
  }
  UNREACHABLE();
}

// ---------------------------------------------------------------------------
// KDFs (draft-ietf-hpke-hpke-06, Section 4)

DataPointer ComputeHmac(const HpkeKdf& kdf,
                        const Bytes& key,
                        std::initializer_list<Bytes> data) {
  const Digest md = Digest::FromName(kdf.digest_name);
  auto ctx = HMACCtxPointer::New();
  if (!md || !ctx || !ctx.init({key.data, key.len}, md)) return {};
  for (const auto& part : data) {
    if (part.len != 0 && !ctx.update({part.data, part.len})) return {};
  }
  return ctx.digest();
}

// HKDF-Extract (RFC 5869). An empty salt is replaced by Nh zero bytes.
DataPointer Extract(const HpkeKdf& kdf, Bytes salt, const Bytes& ikm) {
  static constexpr unsigned char kZeros[kMaxNh] = {};
  CHECK_EQ(kdf.kind, HpkeKdfKind::kHkdf);
  if (salt.len == 0) salt = {kZeros, kdf.nh};
  return ComputeHmac(kdf, salt, {ikm});
}

// HKDF-Expand (RFC 5869).
DataPointer Expand(const HpkeKdf& kdf,
                   const Bytes& prk,
                   const Bytes& info,
                   size_t length) {
  CHECK_EQ(kdf.kind, HpkeKdfKind::kHkdf);
  CHECK_GT(length, 0);
  CHECK_LE(length, 255 * kdf.nh);
  auto out = DataPointer::Alloc(length);
  if (!out) return {};
  auto* dest = out.get<unsigned char>();
  DataPointer block;
  for (size_t offset = 0, i = 1; offset < length; i++) {
    const unsigned char counter = static_cast<unsigned char>(i);
    block = ComputeHmac(kdf, prk, {View(block), info, {&counter, 1}});
    if (!block) return {};
    const size_t n = std::min(block.size(), length - offset);
    memcpy(dest + offset, block.get(), n);
    offset += n;
  }
  return out;
}

// Derive() of a one-stage KDF.
DataPointer Derive(const HpkeKdf& kdf, const Bytes& ikm, size_t length) {
  CHECK_GT(length, 0);
  switch (kdf.kind) {
    case HpkeKdfKind::kShake: {
      const Digest md = Digest::FromName(kdf.digest_name);
      if (!md) return {};
      return ncrypto::xofHashDigest(ikm, md.get(), length);
    }
    case HpkeKdfKind::kTurboShake: {
      auto out = DataPointer::Alloc(length);
      if (!out) return {};
      if (kdf.id == kTurboShake128.id) {
        TurboSHAKE128(ikm.data,
                      ikm.len,
                      kTurboShakeDomainSeparation,
                      out.get<uint8_t>(),
                      length);
      } else {
        TurboSHAKE256(ikm.data,
                      ikm.len,
                      kTurboShakeDomainSeparation,
                      out.get<uint8_t>(),
                      length);
      }
      return out;
    }
    case HpkeKdfKind::kHkdf:
      break;
  }
  UNREACHABLE();
}

// LabeledExtract(salt, label, ikm)
DataPointer LabeledExtract(const HpkeKdf& kdf,
                           const Bytes& suite_id,
                           const Bytes& salt,
                           std::string_view label,
                           const Bytes& ikm) {
  auto labeled_ikm =
      Concat({ToBytes(kHpkeVersion), suite_id, ToBytes(label), ikm});
  if (!labeled_ikm) return {};
  return Extract(kdf, salt, View(labeled_ikm));
}

// LabeledExpand(prk, label, info, L)
DataPointer LabeledExpand(const HpkeKdf& kdf,
                          const Bytes& suite_id,
                          const Bytes& prk,
                          std::string_view label,
                          const Bytes& info,
                          size_t length) {
  auto labeled_info = Concat({View(I2OSP2(length)),
                              ToBytes(kHpkeVersion),
                              suite_id,
                              ToBytes(label),
                              info});
  if (!labeled_info) return {};
  return Expand(kdf, prk, View(labeled_info), length);
}

// LabeledDerive(ikm, label, context, L)
DataPointer LabeledDerive(const HpkeKdf& kdf,
                          const Bytes& suite_id,
                          const Bytes& ikm,
                          std::string_view label,
                          const Bytes& context,
                          size_t length) {
  auto labeled_ikm = Concat({ikm,
                             ToBytes(kHpkeVersion),
                             suite_id,
                             View(I2OSP2(label.size())),
                             ToBytes(label),
                             View(I2OSP2(length)),
                             context});
  if (!labeled_ikm) return {};
  return Derive(kdf, View(labeled_ikm), length);
}

// ---------------------------------------------------------------------------
// DHKEM (draft-ietf-hpke-hpke-06, Section 4.1)

EVPKeyPointer ToEVPKey(ECKeyPointer&& ec_key) {
  auto key = EVPKeyPointer::New();
  if (!key || !key.assign(ec_key)) return {};
#if NCRYPTO_USE_BORINGSSL
  ec_key.release();
#endif
  return key;
}

// Creates a NIST curve private key from a scalar in [1, n - 1].
EVPKeyPointer EcKeyFromScalar(int nid, const BignumPointer& scalar) {
  auto ec_key = ECKeyPointer::NewByCurveName(nid);
  if (!ec_key) return {};
  const EC_GROUP* group = ec_key.getGroup();
  auto point = ECPointPointer::New(group);
  if (!point || !point.mul(group, scalar.get()) ||
      !ec_key.setPrivateKey(scalar) || !ec_key.setPublicKey(point)) {
    return {};
  }
  return ToEVPKey(std::move(ec_key));
}

// Imports an uncompressed NIST curve point and validates it.
EVPKeyPointer EcKeyFromPoint(int nid, const Bytes& encoded) {
  if (encoded.len == 0 || encoded.data[0] != kUncompressedPointPrefix) {
    return {};
  }
  auto ec_key = ECKeyPointer::NewByCurveName(nid);
  if (!ec_key) return {};
  const EC_GROUP* group = ec_key.getGroup();
  auto point = ECPointPointer::New(group);
  if (!point || !point.setFromBuffer(encoded, group) ||
      !ec_key.setPublicKey(point)) {
    return {};
  }
  auto key = ToEVPKey(std::move(ec_key));
  if (!key) return {};
  auto ctx = key.newCtx();
  if (!ctx || !ctx.publicCheck()) return {};
  return key;
}

// SerializePublicKey()
DataPointer SerializePublicKey(const HpkeKem& kem, const EVPKeyPointer& key) {
  if (kem.curve_nid == NID_undef) {
    auto out = key.rawPublicKey();
    if (!out || out.size() != kem.n_pk) return {};
    return out;
  }
  // Ec::TryExportPublic() has no BoringSSL implementation, so fall back to
  // encoding the EC_KEY's public point.
  if (auto out = Ec::TryExportPublic(key, POINT_CONVERSION_UNCOMPRESSED)) {
    if (out.size() != kem.n_pk) return {};
    return out;
  }
  ECKeyPointer ec_key(key);
  if (!ec_key || ec_key.getPublicKey() == nullptr) return {};
  auto out = DataPointer::Alloc(kem.n_pk);
  if (!out || EC_POINT_point2oct(ec_key.getGroup(),
                                 ec_key.getPublicKey(),
                                 POINT_CONVERSION_UNCOMPRESSED,
                                 out.get<unsigned char>(),
                                 out.size(),
                                 nullptr) != out.size()) {
    return {};
  }
  return out;
}

// DeserializePublicKey()
EVPKeyPointer DeserializePublicKey(const HpkeKem& kem, const Bytes& encoded) {
  if (encoded.len != kem.n_pk) return {};
  if (kem.curve_nid == NID_undef) {
    return EVPKeyPointer::NewRawPublic(*kem.algorithm, encoded);
  }
  return EcKeyFromPoint(kem.curve_nid, encoded);
}

// DeriveKeyPair() for DHKEM (draft-ietf-hpke-hpke-06, Section 7.1.3).
EVPKeyPointer DhkemDeriveKeyPair(const HpkeKem& kem, const Bytes& ikm) {
  const auto suite_id = KemSuiteId(kem);
  auto dkp_prk = LabeledExtract(*kem.kdf, View(suite_id), {}, "dkp_prk", ikm);
  if (!dkp_prk) return {};

  if (kem.curve_nid == NID_undef) {
    auto sk = LabeledExpand(
        *kem.kdf, View(suite_id), View(dkp_prk), "sk", {}, kem.n_sk);
    if (!sk) return {};
    return EVPKeyPointer::NewRawPrivate(*kem.algorithm, View(sk));
  }

  auto group = ncrypto::ECGroupPointer::NewByCurveName(kem.curve_nid);
  if (!group) return {};
  const BIGNUM* order = EC_GROUP_get0_order(group.get());
  if (order == nullptr) return {};
  for (unsigned int counter = 0; counter <= 255; counter++) {
    const unsigned char counter_byte = static_cast<unsigned char>(counter);
    auto bytes = LabeledExpand(*kem.kdf,
                               View(suite_id),
                               View(dkp_prk),
                               "candidate",
                               {&counter_byte, 1},
                               kem.n_sk);
    if (!bytes) return {};
    bytes.get<unsigned char>()[0] &= kem.bitmask;
    BignumPointer sk(bytes.get<unsigned char>(), bytes.size());
    if (!sk) return {};
    if (!sk.isZero() && BN_cmp(sk.get(), order) < 0) {
      return EcKeyFromScalar(kem.curve_nid, sk);
    }
  }
  // DeriveKeyPairError
  return {};
}

// DH(), rejecting the all-zero output of X25519 and X448.
DataPointer DiffieHellman(const EVPKeyPointer& private_key,
                          const EVPKeyPointer& public_key) {
  auto dh = DHPointer::stateless(private_key, public_key);
  if (!dh || IsAllZero(dh)) return {};
  return dh;
}

// ExtractAndExpand(dh, kem_context)
DataPointer ExtractAndExpand(const HpkeKem& kem,
                             const DataPointer& dh,
                             const DataPointer& kem_context) {
  const auto suite_id = KemSuiteId(kem);
  auto eae_prk =
      LabeledExtract(*kem.kdf, View(suite_id), {}, "eae_prk", View(dh));
  if (!eae_prk) return {};
  return LabeledExpand(*kem.kdf,
                       View(suite_id),
                       View(eae_prk),
                       "shared_secret",
                       View(kem_context),
                       kem.n_secret);
}

// DeriveKeyPair() for ML-KEM and the hybrid KEMs
// (draft-ietf-hpke-pq-05, Section 3), which derive the private key seed with
// SHAKE256.LabeledDerive().
DataPointer DerivePqSeed(const HpkeKem& kem, const Bytes& ikm) {
  const auto suite_id = KemSuiteId(kem);
  return LabeledDerive(
      kShake256, View(suite_id), ikm, "DeriveKeyPair", {}, kem.n_sk);
}

struct Encapsulation final {
  DataPointer shared_secret;
  DataPointer enc;
};

std::optional<Encapsulation> Encap(const HpkeKem& kem,
                                   const KeyObjectData& recipient_key) {
  switch (kem.kind) {
    case HpkeKemKind::kDhkem: {
      const EVPKeyPointer& pk_r = recipient_key.GetAsymmetricKey();
      // GenerateKeyPair() is implemented as DeriveKeyPair(random(Nsk)), as
      // permitted by draft-ietf-hpke-hpke-06, Section 4.
      auto ikm = DataPointer::Alloc(kem.n_sk);
      if (!ikm || !ncrypto::CSPRNG(ikm.get(), ikm.size())) return std::nullopt;
      auto sk_e = DhkemDeriveKeyPair(kem, View(ikm));
      if (!sk_e) return std::nullopt;
      auto dh = DiffieHellman(sk_e, pk_r);
      auto enc = SerializePublicKey(kem, sk_e);
      auto pk_rm = SerializePublicKey(kem, pk_r);
      if (!dh || !enc || !pk_rm) return std::nullopt;
      auto kem_context = Concat({View(enc), View(pk_rm)});
      if (!kem_context) return std::nullopt;
      auto shared_secret = ExtractAndExpand(kem, dh, kem_context);
      if (!shared_secret) return std::nullopt;
      return Encapsulation{std::move(shared_secret), std::move(enc)};
    }
    case HpkeKemKind::kMlKem:
    case HpkeKemKind::kHybrid: {
      const HybridKemKey* hybrid = recipient_key.GetHybridKemKey();
      auto result =
          hybrid != nullptr
              ? hybrid->Encapsulate()
              : ncrypto::KEM::Encapsulate(recipient_key.GetAsymmetricKey());
      if (!result || result->shared_key.size() != kem.n_secret ||
          result->ciphertext.size() != kem.n_enc) {
        return std::nullopt;
      }
      return Encapsulation{std::move(result->shared_key),
                           std::move(result->ciphertext)};
    }
  }
  UNREACHABLE();
}

DataPointer Decap(const HpkeKem& kem,
                  const KeyObjectData& recipient_key,
                  const Bytes& enc) {
  if (enc.len != kem.n_enc) return {};
  switch (kem.kind) {
    case HpkeKemKind::kDhkem: {
      const EVPKeyPointer& sk_r = recipient_key.GetAsymmetricKey();
      auto pk_e = DeserializePublicKey(kem, enc);
      if (!pk_e) return {};
      auto dh = DiffieHellman(sk_r, pk_e);
      auto pk_rm = SerializePublicKey(kem, sk_r);
      if (!dh || !pk_rm) return {};
      auto kem_context = Concat({enc, View(pk_rm)});
      if (!kem_context) return {};
      return ExtractAndExpand(kem, dh, kem_context);
    }
    case HpkeKemKind::kMlKem:
    case HpkeKemKind::kHybrid: {
      const HybridKemKey* hybrid = recipient_key.GetHybridKemKey();
      auto shared_secret =
          hybrid != nullptr
              ? hybrid->Decapsulate(enc)
              : ncrypto::KEM::Decapsulate(recipient_key.GetAsymmetricKey(),
                                          {enc.data, enc.len});
      if (!shared_secret || shared_secret.size() != kem.n_secret) return {};
      return shared_secret;
    }
  }
  UNREACHABLE();
}

// ---------------------------------------------------------------------------
// AEAD

DataPointer AeadSeal(const HpkeAead& aead,
                     const DataPointer& key,
                     const unsigned char* nonce,
                     const Bytes& aad,
                     const Bytes& plaintext) {
  CHECK_NOT_NULL(aead.cipher_name);
  CHECK_EQ(key.size(), aead.nk);
  const Cipher cipher = Cipher::FromName(aead.cipher_name);
  auto ctx = CipherCtxPointer::New();
  if (!cipher || !ctx ||
      !ctx.init(cipher, true, key.get<unsigned char>(), nonce)) {
    return {};
  }
  int len = 0;
  if (aad.len != 0 && !ctx.update(aad, nullptr, &len)) return {};
  auto out = DataPointer::Alloc(plaintext.len + kAeadTagLength);
  if (!out) return {};
  auto* dest = out.get<unsigned char>();
  size_t written = 0;
  if (plaintext.len != 0) {
    if (!ctx.update(plaintext, dest, &len)) return {};
    written = static_cast<size_t>(len);
  }
  if (!ctx.update({}, dest + written, &len, true)) return {};
  written += static_cast<size_t>(len);
  if (written != plaintext.len ||
      !ctx.getAeadTag(kAeadTagLength, dest + plaintext.len)) {
    return {};
  }
  return out;
}

std::optional<DataPointer> AeadOpen(const HpkeAead& aead,
                                    const DataPointer& key,
                                    const unsigned char* nonce,
                                    const Bytes& aad,
                                    const Bytes& ciphertext) {
  CHECK_NOT_NULL(aead.cipher_name);
  CHECK_EQ(key.size(), aead.nk);
  if (ciphertext.len < kAeadTagLength) return std::nullopt;
  const size_t plaintext_length = ciphertext.len - kAeadTagLength;
  const Cipher cipher = Cipher::FromName(aead.cipher_name);
  auto ctx = CipherCtxPointer::New();
  if (!cipher || !ctx ||
      !ctx.init(cipher, false, key.get<unsigned char>(), nonce)) {
    return std::nullopt;
  }
  int len = 0;
  if (aad.len != 0 && !ctx.update(aad, nullptr, &len)) return std::nullopt;
  DataPointer out;
  unsigned char scratch[kAeadTagLength];
  unsigned char* dest = scratch;
  size_t written = 0;
  if (plaintext_length != 0) {
    out = DataPointer::Alloc(plaintext_length);
    if (!out) return std::nullopt;
    dest = out.get<unsigned char>();
    if (!ctx.update(Slice(ciphertext, 0, plaintext_length), dest, &len)) {
      return std::nullopt;
    }
    written = static_cast<size_t>(len);
  }
  const Bytes tag = Slice(ciphertext, plaintext_length, kAeadTagLength);
  if (!ctx.setAeadTag(
          {reinterpret_cast<const char*>(tag.data), kAeadTagLength}) ||
      !ctx.update({}, dest + written, &len, true)) {
    return std::nullopt;
  }
  written += static_cast<size_t>(len);
  if (written != plaintext_length) return std::nullopt;
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// HpkeSuite

const HpkeKem* FindHpkeKem(uint32_t kem_id) {
  for (const auto& kem : kKems) {
    if (kem.id == kem_id) return IsAvailable(kem) ? &kem : nullptr;
  }
  return nullptr;
}

size_t HpkeKemPrivateKeyLength(const HpkeKem& kem) {
  return kem.n_sk;
}

std::optional<HpkeSuite> HpkeSuite::Find(uint32_t kem_id,
                                         uint32_t kdf_id,
                                         uint32_t aead_id) {
  const HpkeKem* kem = FindHpkeKem(kem_id);
  const HpkeKdf* kdf = nullptr;
  const HpkeAead* aead = nullptr;
  for (const HpkeKdf* candidate : kKdfs) {
    if (candidate->id == kdf_id && IsAvailable(*candidate)) kdf = candidate;
  }
  for (const HpkeAead* candidate : kAeads) {
    if (candidate->id == aead_id && IsAvailable(*candidate)) aead = candidate;
  }
  if (kem == nullptr || kdf == nullptr || aead == nullptr) return std::nullopt;
  return HpkeSuite(kem, kdf, aead);
}

bool HpkeSuite::is_export_only() const {
  return aead_->id == kExportOnlyAeadId;
}

size_t HpkeSuite::encapsulated_key_length() const {
  return kem_->n_enc;
}

size_t HpkeSuite::max_export_length() const {
  // Two-stage KDFs are limited by HKDF-Expand, one-stage KDFs by the two-byte
  // length in LabeledDerive().
  return kdf_->kind == HpkeKdfKind::kHkdf ? 255 * kdf_->nh : 0xFFFF;
}

bool HpkeSuite::IsCompatibleKey(const KeyObjectData& key) const {
  if (!key || key.GetKeyType() == kKeyTypeSecret) return false;
  const HybridKemKey* hybrid = key.GetHybridKemKey();
  if (kem_->kind == HpkeKemKind::kHybrid) {
    return hybrid != nullptr && &hybrid->algorithm() == kem_->hybrid;
  }
  if (hybrid != nullptr) return false;
  const EVPKeyPointer& pkey = key.GetAsymmetricKey();
  if (kem_->curve_nid != NID_undef) {
    return pkey.isA(KeyAlgorithm::EC) &&
           Ec::GetCurveId(pkey) == kem_->curve_nid;
  }
  return pkey.isA(*kem_->algorithm);
}

HpkeSetupInputsError ValidateHpkeSetupInputs(const HpkeSetupInputs& inputs) {
  if (inputs.info.len > kMaxSetupInputLength ||
      inputs.psk.len > kMaxSetupInputLength ||
      inputs.psk_id.len > kMaxSetupInputLength) {
    return HpkeSetupInputsError::kInputTooLong;
  }
  if ((inputs.psk.len == 0) != (inputs.psk_id.len == 0)) {
    return HpkeSetupInputsError::kInconsistentPsk;
  }
  if (inputs.psk.len != 0 && inputs.psk.len < kMinPskLength) {
    return HpkeSetupInputsError::kPskTooShort;
  }
  return HpkeSetupInputsError::kNone;
}

// ---------------------------------------------------------------------------
// HpkeContext

HpkeContext::HpkeContext(const HpkeSuite& suite,
                         Role role,
                         DataPointer&& key,
                         DataPointer&& base_nonce,
                         DataPointer&& exporter_secret)
    : suite_(suite),
      role_(role),
      key_(std::move(key)),
      base_nonce_(std::move(base_nonce)),
      exporter_secret_(std::move(exporter_secret)) {}

// KeySchedule<ROLE>() with CombineSecrets_TwoStage() or
// CombineSecrets_OneStage() (draft-ietf-hpke-hpke-06, Section 5.1).
std::optional<HpkeContext> HpkeContext::KeySchedule(
    const HpkeSuite& suite,
    Role role,
    const Bytes& shared_secret,
    const HpkeSetupInputs& inputs) {
  CHECK_EQ(ValidateHpkeSetupInputs(inputs), HpkeSetupInputsError::kNone);
  const unsigned char mode = static_cast<unsigned char>(
      inputs.psk.len != 0 ? HpkeMode::kPsk : HpkeMode::kBase);
  const HpkeKdf& kdf = suite.kdf();
  const auto suite_id = HpkeSuiteId(suite);
  const size_t nk = suite.aead().nk;
  const size_t nn = suite.is_export_only() ? 0 : kAeadNonceLength;
  const size_t nh = kdf.nh;

  DataPointer key;
  DataPointer base_nonce;
  DataPointer exporter_secret;

  if (kdf.kind == HpkeKdfKind::kHkdf) {
    auto psk_id_hash =
        LabeledExtract(kdf, View(suite_id), {}, "psk_id_hash", inputs.psk_id);
    auto info_hash =
        LabeledExtract(kdf, View(suite_id), {}, "info_hash", inputs.info);
    if (!psk_id_hash || !info_hash) return std::nullopt;
    auto key_schedule_context =
        Concat({{&mode, 1}, View(psk_id_hash), View(info_hash)});
    auto secret = LabeledExtract(
        kdf, View(suite_id), shared_secret, "secret", inputs.psk);
    if (!key_schedule_context || !secret) return std::nullopt;
    if (nk != 0) {
      key = LabeledExpand(kdf,
                          View(suite_id),
                          View(secret),
                          "key",
                          View(key_schedule_context),
                          nk);
      if (!key) return std::nullopt;
    }
    if (nn != 0) {
      base_nonce = LabeledExpand(kdf,
                                 View(suite_id),
                                 View(secret),
                                 "base_nonce",
                                 View(key_schedule_context),
                                 nn);
      if (!base_nonce) return std::nullopt;
    }
    exporter_secret = LabeledExpand(kdf,
                                    View(suite_id),
                                    View(secret),
                                    "exp",
                                    View(key_schedule_context),
                                    nh);
  } else {
    auto secrets = Concat({View(I2OSP2(inputs.psk.len)),
                           inputs.psk,
                           View(I2OSP2(shared_secret.len)),
                           shared_secret});
    auto context = Concat({{&mode, 1},
                           View(I2OSP2(inputs.psk_id.len)),
                           inputs.psk_id,
                           View(I2OSP2(inputs.info.len)),
                           inputs.info});
    if (!secrets || !context) return std::nullopt;
    auto secret = LabeledDerive(kdf,
                                View(suite_id),
                                View(secrets),
                                "secret",
                                View(context),
                                nk + nn + nh);
    if (!secret) return std::nullopt;
    const Bytes all = View(secret);
    key = Copy(Slice(all, 0, nk));
    base_nonce = Copy(Slice(all, nk, nn));
    exporter_secret = Copy(Slice(all, nk + nn, nh));
    if ((nk != 0 && !key) || (nn != 0 && !base_nonce)) return std::nullopt;
  }
  if (!exporter_secret) return std::nullopt;

  return HpkeContext(suite,
                     role,
                     std::move(key),
                     std::move(base_nonce),
                     std::move(exporter_secret));
}

std::optional<HpkeContext::SenderSetup> HpkeContext::SetupSender(
    const HpkeSuite& suite,
    const KeyObjectData& recipient_key,
    const HpkeSetupInputs& inputs) {
  CHECK(suite.IsCompatibleKey(recipient_key));
  auto encapsulation = Encap(suite.kem(), recipient_key);
  if (!encapsulation) return std::nullopt;
  auto context = KeySchedule(
      suite, Role::kSender, View(encapsulation->shared_secret), inputs);
  if (!context) return std::nullopt;
  return SenderSetup{std::move(encapsulation->enc), std::move(*context)};
}

std::optional<HpkeContext> HpkeContext::SetupRecipient(
    const HpkeSuite& suite,
    const KeyObjectData& recipient_key,
    const Bytes& enc,
    const HpkeSetupInputs& inputs) {
  CHECK(suite.IsCompatibleKey(recipient_key));
  CHECK_EQ(recipient_key.GetKeyType(), kKeyTypePrivate);
  auto shared_secret = Decap(suite.kem(), recipient_key, enc);
  if (!shared_secret) return std::nullopt;
  return KeySchedule(suite, Role::kRecipient, View(shared_secret), inputs);
}

bool HpkeContext::message_limit_reached() const {
  // The specification allows up to 2^(8*Nn) - 1 messages. A 64-bit sequence
  // number cannot realistically be exhausted, but is still bounded.
  return seq_ == std::numeric_limits<uint64_t>::max();
}

// ComputeNonce(seq)
void HpkeContext::ComputeNonce(unsigned char* nonce) const {
  CHECK_EQ(base_nonce_.size(), kAeadNonceLength);
  memcpy(nonce, base_nonce_.get(), kAeadNonceLength);
  uint64_t seq = seq_;
  for (size_t i = 0; i < sizeof(seq); i++) {
    nonce[kAeadNonceLength - 1 - i] ^= static_cast<unsigned char>(seq & 0xFF);
    seq >>= 8;
  }
}

std::optional<DataPointer> HpkeContext::Seal(const Bytes& aad,
                                             const Bytes& plaintext) {
  CHECK_EQ(role_, Role::kSender);
  CHECK(!suite_.is_export_only());
  if (message_limit_reached()) return std::nullopt;
  unsigned char nonce[kAeadNonceLength];
  ComputeNonce(nonce);
  auto ciphertext = AeadSeal(suite_.aead(), key_, nonce, aad, plaintext);
  if (!ciphertext) return std::nullopt;
  seq_++;
  return ciphertext;
}

std::optional<DataPointer> HpkeContext::Open(const Bytes& aad,
                                             const Bytes& ciphertext) {
  CHECK_EQ(role_, Role::kRecipient);
  CHECK(!suite_.is_export_only());
  if (message_limit_reached()) return std::nullopt;
  unsigned char nonce[kAeadNonceLength];
  ComputeNonce(nonce);
  auto plaintext = AeadOpen(suite_.aead(), key_, nonce, aad, ciphertext);
  if (!plaintext) return std::nullopt;
  seq_++;
  return plaintext;
}

DataPointer HpkeContext::Export(const Bytes& exporter_context,
                                size_t length) const {
  CHECK_GT(length, 0);
  CHECK_LE(length, suite_.max_export_length());
  const auto suite_id = HpkeSuiteId(suite_);
  if (suite_.kdf().kind == HpkeKdfKind::kHkdf) {
    return LabeledExpand(suite_.kdf(),
                         View(suite_id),
                         View(exporter_secret_),
                         "sec",
                         exporter_context,
                         length);
  }
  return LabeledDerive(suite_.kdf(),
                       View(suite_id),
                       View(exporter_secret_),
                       "sec",
                       exporter_context,
                       length);
}

size_t HpkeContext::SizeInBytes() const {
  return key_.size() + base_nonce_.size() + exporter_secret_.size();
}

KeyObjectData HpkeDeriveKeyPair(const HpkeKem& kem, const Bytes& ikm) {
  switch (kem.kind) {
    case HpkeKemKind::kDhkem: {
      auto key = DhkemDeriveKeyPair(kem, ikm);
      if (!key) return {};
      return KeyObjectData::CreateAsymmetric(kKeyTypePrivate, std::move(key));
    }
    case HpkeKemKind::kMlKem: {
      auto seed = DerivePqSeed(kem, ikm);
      if (!seed) return {};
      auto key = EVPKeyPointer::NewRawSeed(*kem.algorithm, View(seed));
      if (!key) return {};
      return KeyObjectData::CreateAsymmetric(kKeyTypePrivate, std::move(key));
    }
    case HpkeKemKind::kHybrid: {
      auto seed = DerivePqSeed(kem, ikm);
      if (!seed) return {};
      auto key = HybridKemKey::FromSeed(*kem.hybrid, View(seed));
      if (!key) return {};
      return KeyObjectData::CreateHybridKem(kKeyTypePrivate, std::move(key));
    }
  }
  UNREACHABLE();
}

// ---------------------------------------------------------------------------
// JavaScript bindings

namespace {

std::optional<HpkeSuite> GetSuiteFromJs(Environment* env,
                                        const FunctionCallbackInfo<Value>& args,
                                        unsigned int offset) {
  CHECK(args[offset]->IsUint32());
  CHECK(args[offset + 1]->IsUint32());
  CHECK(args[offset + 2]->IsUint32());
  auto suite = HpkeSuite::Find(args[offset].As<v8::Uint32>()->Value(),
                               args[offset + 1].As<v8::Uint32>()->Value(),
                               args[offset + 2].As<v8::Uint32>()->Value());
  if (!suite) {
    THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(env,
                                           "Unsupported HPKE cipher suite");
  }
  return suite;
}

bool CheckCompatibleKey(Environment* env,
                        const HpkeSuite& suite,
                        const KeyObjectData& key) {
  if (suite.IsCompatibleKey(key)) return true;
  THROW_ERR_CRYPTO_INVALID_KEYTYPE(env,
                                   "The key is not compatible with the HPKE "
                                   "KEM");
  return false;
}

bool CheckSetupInputs(Environment* env, const HpkeSetupInputs& inputs) {
  switch (ValidateHpkeSetupInputs(inputs)) {
    case HpkeSetupInputsError::kNone:
      return true;
    case HpkeSetupInputsError::kInconsistentPsk:
      THROW_ERR_INVALID_ARG_VALUE(
          env, "The psk and pskId options must be provided together");
      return false;
    case HpkeSetupInputsError::kPskTooShort:
      THROW_ERR_INVALID_ARG_VALUE(env, "The psk must be at least 32 bytes");
      return false;
    case HpkeSetupInputsError::kInputTooLong:
      THROW_ERR_OUT_OF_RANGE(
          env, "The info, psk and pskId must not exceed 65535 bytes");
      return false;
  }
  UNREACHABLE();
}

bool CheckInputSize(Environment* env,
                    const ArrayBufferOrViewContents<unsigned char>& data,
                    const char* name) {
  if (data.size() <= INT_MAX) return true;
  THROW_ERR_OUT_OF_RANGE(env, "The %s is too large", name);
  return false;
}

MaybeLocal<Value> ToBuffer(Environment* env, std::optional<DataPointer>* data) {
  ByteSource source = ByteSource::Allocated((*data)->release());
  Local<Uint8Array> buffer;
  if (!source.ToBuffer(env).ToLocal(&buffer)) return {};
  return buffer;
}

}  // namespace

HpkeContextHandle::HpkeContextHandle(Environment* env, Local<Object> wrap)
    : BaseObject(env, wrap) {
  MakeWeak();
}

void HpkeContextHandle::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackFieldWithSize("context",
                              context_ ? context_->SizeInBytes() : 0);
}

void HpkeContextHandle::Initialize(Environment* env, Local<Object> target) {
  Isolate* isolate = env->isolate();
  Local<FunctionTemplate> t = NewFunctionTemplate(isolate, New);
  t->InstanceTemplate()->SetInternalFieldCount(
      HpkeContextHandle::kInternalFieldCount);
  SetProtoMethod(isolate, t, "setupSender", SetupSender);
  SetProtoMethod(isolate, t, "setupRecipient", SetupRecipient);
  SetProtoMethod(isolate, t, "seal", Seal);
  SetProtoMethod(isolate, t, "open", Open);
  SetProtoMethod(isolate, t, "export", Export);
  SetConstructorFunction(env->context(), target, "HpkeContext", t);
}

void HpkeContextHandle::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);
  registry->Register(SetupSender);
  registry->Register(SetupRecipient);
  registry->Register(Seal);
  registry->Register(Open);
  registry->Register(Export);
}

void HpkeContextHandle::New(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.IsConstructCall());
  Environment* env = Environment::GetCurrent(args);
  new HpkeContextHandle(env, args.This());
}

// setupSender(kem, kdf, aead, ...key, info, psk, pskId) returns enc.
void HpkeContextHandle::SetupSender(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  HpkeContextHandle* handle;
  ASSIGN_OR_RETURN_UNWRAP(&handle, args.This());
  CHECK(!handle->context_);
  ClearErrorOnReturn clear_error_on_return;

  auto suite = GetSuiteFromJs(env, args, 0);
  if (!suite) return;
  unsigned int offset = 3;
  auto key = KeyObjectData::GetPublicOrPrivateKeyFromJs(
      args, &offset, false, HybridKemKeys::kAccept);
  if (!key || !CheckCompatibleKey(env, *suite, key)) return;
  ArrayBufferOrViewContents<unsigned char> info(args[offset]);
  ArrayBufferOrViewContents<unsigned char> psk(args[offset + 1]);
  ArrayBufferOrViewContents<unsigned char> psk_id(args[offset + 2]);
  const HpkeSetupInputs inputs{View(info), View(psk), View(psk_id)};
  if (!CheckSetupInputs(env, inputs)) return;

  auto setup = HpkeContext::SetupSender(*suite, key, inputs);
  if (!setup) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "HPKE encapsulation failed");
  }
  ByteSource enc = ByteSource::Allocated(setup->enc.release());
  Local<Uint8Array> enc_buffer;
  if (!enc.ToBuffer(env).ToLocal(&enc_buffer)) return;
  handle->context_.emplace(std::move(setup->context));
  args.GetReturnValue().Set(enc_buffer);
}

// setupRecipient(kem, kdf, aead, ...key, enc, info, psk, pskId)
void HpkeContextHandle::SetupRecipient(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  HpkeContextHandle* handle;
  ASSIGN_OR_RETURN_UNWRAP(&handle, args.This());
  CHECK(!handle->context_);
  ClearErrorOnReturn clear_error_on_return;

  auto suite = GetSuiteFromJs(env, args, 0);
  if (!suite) return;
  unsigned int offset = 3;
  auto key = KeyObjectData::GetPrivateKeyFromJs(
      args, &offset, true, HybridKemKeys::kAccept);
  if (!key || !CheckCompatibleKey(env, *suite, key)) return;
  ArrayBufferOrViewContents<unsigned char> enc(args[offset]);
  ArrayBufferOrViewContents<unsigned char> info(args[offset + 1]);
  ArrayBufferOrViewContents<unsigned char> psk(args[offset + 2]);
  ArrayBufferOrViewContents<unsigned char> psk_id(args[offset + 3]);
  const HpkeSetupInputs inputs{View(info), View(psk), View(psk_id)};
  if (!CheckSetupInputs(env, inputs)) return;

  auto context = HpkeContext::SetupRecipient(*suite, key, View(enc), inputs);
  if (!context) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "HPKE decapsulation failed");
  }
  handle->context_.emplace(std::move(*context));
}

// seal(plaintext, aad)
void HpkeContextHandle::Seal(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  HpkeContextHandle* handle;
  ASSIGN_OR_RETURN_UNWRAP(&handle, args.This());
  CHECK(handle->context_);
  ClearErrorOnReturn clear_error_on_return;

  ArrayBufferOrViewContents<unsigned char> plaintext(args[0]);
  ArrayBufferOrViewContents<unsigned char> aad(args[1]);
  if (!CheckInputSize(env, plaintext, "plaintext") ||
      !CheckInputSize(env, aad, "aad")) {
    return;
  }
  if (handle->context_->message_limit_reached()) {
    return THROW_ERR_CRYPTO_INVALID_STATE(env, "HPKE message limit reached");
  }
  auto ciphertext = handle->context_->Seal(View(aad), View(plaintext));
  if (!ciphertext) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "HPKE seal failed");
  }
  Local<Value> result;
  if (ToBuffer(env, &ciphertext).ToLocal(&result)) {
    args.GetReturnValue().Set(result);
  }
}

// open(ciphertext, aad)
void HpkeContextHandle::Open(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  HpkeContextHandle* handle;
  ASSIGN_OR_RETURN_UNWRAP(&handle, args.This());
  CHECK(handle->context_);
  ClearErrorOnReturn clear_error_on_return;

  ArrayBufferOrViewContents<unsigned char> ciphertext(args[0]);
  ArrayBufferOrViewContents<unsigned char> aad(args[1]);
  if (!CheckInputSize(env, ciphertext, "ciphertext") ||
      !CheckInputSize(env, aad, "aad")) {
    return;
  }
  if (handle->context_->message_limit_reached()) {
    return THROW_ERR_CRYPTO_INVALID_STATE(env, "HPKE message limit reached");
  }
  auto plaintext = handle->context_->Open(View(aad), View(ciphertext));
  if (!plaintext) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "HPKE open failed");
  }
  Local<Value> result;
  if (ToBuffer(env, &plaintext).ToLocal(&result)) {
    args.GetReturnValue().Set(result);
  }
}

// export(exporterContext, length)
void HpkeContextHandle::Export(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  HpkeContextHandle* handle;
  ASSIGN_OR_RETURN_UNWRAP(&handle, args.This());
  CHECK(handle->context_);
  ClearErrorOnReturn clear_error_on_return;

  ArrayBufferOrViewContents<unsigned char> exporter_context(args[0]);
  CHECK(args[1]->IsUint32());
  const size_t length = args[1].As<v8::Uint32>()->Value();
  const size_t max_length = handle->context_->suite().max_export_length();
  if (!CheckInputSize(env, exporter_context, "exporter context")) return;
  if (length == 0 || length > max_length) {
    return THROW_ERR_OUT_OF_RANGE(
        env,
        "The length must be between 1 and %zu for this cipher suite",
        max_length);
  }
  auto secret = handle->context_->Export(View(exporter_context), length);
  if (!secret) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "HPKE export failed");
  }
  std::optional<DataPointer> out(std::move(secret));
  Local<Value> result;
  if (ToBuffer(env, &out).ToLocal(&result)) {
    args.GetReturnValue().Set(result);
  }
}

// ---------------------------------------------------------------------------
// Single-shot jobs

HpkeConfig::HpkeConfig(HpkeConfig&& other) noexcept
    : operation(other.operation),
      suite(std::move(other.suite)),
      key(std::move(other.key)),
      enc(std::move(other.enc)),
      info(std::move(other.info)),
      psk(std::move(other.psk)),
      psk_id(std::move(other.psk_id)),
      aad(std::move(other.aad)),
      input(std::move(other.input)) {}

HpkeConfig& HpkeConfig::operator=(HpkeConfig&& other) noexcept {
  if (&other == this) return *this;
  this->~HpkeConfig();
  return *new (this) HpkeConfig(std::move(other));
}

void HpkeConfig::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackField("key", key);
  // The other buffers are only owned in async mode, where they are copies.
  tracker->TrackFieldWithSize("enc", enc.size());
  tracker->TrackFieldWithSize("info", info.size());
  tracker->TrackFieldWithSize("psk", psk.size());
  tracker->TrackFieldWithSize("psk_id", psk_id.size());
  tracker->TrackFieldWithSize("aad", aad.size());
  tracker->TrackFieldWithSize("input", input.size());
}

// HpkeSealJob(mode, kem, kdf, aead, ...key, info, psk, pskId, aad, plaintext)
// HpkeOpenJob(mode, kem, kdf, aead, ...key, enc, info, psk, pskId, aad,
//             ciphertext)
template <HpkeOperation Operation>
Maybe<void> HpkeTraits<Operation>::AdditionalConfig(
    CryptoJobMode mode,
    const FunctionCallbackInfo<Value>& args,
    unsigned int offset,
    HpkeConfig* params) {
  Environment* env = Environment::GetCurrent(args);
  params->operation = Operation;
  params->suite = GetSuiteFromJs(env, args, offset);
  if (!params->suite) return Nothing<void>();
  CHECK(!params->suite->is_export_only());

  offset += 3;
  if constexpr (Operation == HpkeOperation::kSeal) {
    params->key = KeyObjectData::GetPublicOrPrivateKeyFromJs(
        args, &offset, false, HybridKemKeys::kAccept);
  } else {
    params->key = KeyObjectData::GetPrivateKeyFromJs(
        args, &offset, true, HybridKemKeys::kAccept);
  }
  if (!params->key || !CheckCompatibleKey(env, *params->suite, params->key)) {
    return Nothing<void>();
  }

  const auto take = [&](const ArrayBufferOrViewContents<unsigned char>& data) {
    return IsCryptoJobAsync(mode) ? data.ToCopy() : data.ToByteSource();
  };

  if constexpr (Operation == HpkeOperation::kOpen) {
    ArrayBufferOrViewContents<unsigned char> enc(args[offset++]);
    params->enc = take(enc);
  }
  ArrayBufferOrViewContents<unsigned char> info(args[offset]);
  ArrayBufferOrViewContents<unsigned char> psk(args[offset + 1]);
  ArrayBufferOrViewContents<unsigned char> psk_id(args[offset + 2]);
  ArrayBufferOrViewContents<unsigned char> aad(args[offset + 3]);
  ArrayBufferOrViewContents<unsigned char> input(args[offset + 4]);
  if (!CheckSetupInputs(env, {View(info), View(psk), View(psk_id)}) ||
      !CheckInputSize(env, aad, "aad") ||
      !CheckInputSize(
          env,
          input,
          Operation == HpkeOperation::kSeal ? "plaintext" : "ciphertext")) {
    return Nothing<void>();
  }
  params->info = take(info);
  params->psk = take(psk);
  params->psk_id = take(psk_id);
  params->aad = take(aad);
  params->input = take(input);
  return v8::JustVoid();
}

template <HpkeOperation Operation>
bool HpkeTraits<Operation>::DeriveBits(Environment* env,
                                       const HpkeConfig& params,
                                       ByteSource* out,
                                       CryptoJobMode mode,
                                       CryptoErrorStore* errors) {
  const HpkeSetupInputs inputs{params.info, params.psk, params.psk_id};
  const auto fail = [&](NodeCryptoError error) {
    errors->Insert(error);
    errors->SetNodeErrorCode("ERR_CRYPTO_OPERATION_FAILED");
    return false;
  };

  if constexpr (Operation == HpkeOperation::kSeal) {
    auto setup = HpkeContext::SetupSender(*params.suite, params.key, inputs);
    if (!setup) return fail(NodeCryptoError::HPKE_ENCAPSULATION_FAILED);
    auto ciphertext = setup->context.Seal(params.aad, params.input);
    if (!ciphertext) return fail(NodeCryptoError::HPKE_SEAL_FAILED);
    // The output is enc || ciphertext; EncodeOutput() splits it.
    auto combined = Concat({View(setup->enc), View(*ciphertext)});
    if (!combined) return fail(NodeCryptoError::ALLOCATION_FAILED);
    *out = ByteSource::Allocated(combined.release());
  } else {
    auto context = HpkeContext::SetupRecipient(
        *params.suite, params.key, params.enc, inputs);
    if (!context) return fail(NodeCryptoError::HPKE_DECAPSULATION_FAILED);
    auto plaintext = context->Open(params.aad, params.input);
    if (!plaintext) return fail(NodeCryptoError::HPKE_OPEN_FAILED);
    *out = ByteSource::Allocated(plaintext->release());
  }
  return true;
}

template <HpkeOperation Operation>
MaybeLocal<Value> HpkeTraits<Operation>::EncodeOutput(Environment* env,
                                                      const HpkeConfig& params,
                                                      ByteSource* out) {
  if constexpr (Operation == HpkeOperation::kOpen) {
    return out->ToBuffer(env);
  } else {
    const size_t enc_length = params.suite->encapsulated_key_length();
    CHECK_GE(out->size(), enc_length);
    const char* data = out->data<char>();
    Local<Object> enc;
    Local<Object> ciphertext;
    if (!Buffer::Copy(env, data, enc_length).ToLocal(&enc) ||
        !Buffer::Copy(env, data + enc_length, out->size() - enc_length)
             .ToLocal(&ciphertext)) {
      return {};
    }
    Local<Value> values[] = {enc, ciphertext};
    return Array::New(env->isolate(), values, arraysize(values));
  }
}

namespace {

// isSupported(kem, kdf, aead)
void IsSupported(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsUint32());
  CHECK(args[1]->IsUint32());
  CHECK(args[2]->IsUint32());
  ClearErrorOnReturn clear_error_on_return;
  const bool supported = HpkeSuite::Find(args[0].As<v8::Uint32>()->Value(),
                                         args[1].As<v8::Uint32>()->Value(),
                                         args[2].As<v8::Uint32>()->Value())
                             .has_value();
  args.GetReturnValue().Set(supported);
}

// deriveKeyPair(kem, ikm) returns the private KeyObjectHandle.
void DeriveKeyPair(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK(args[0]->IsUint32());
  ClearErrorOnReturn clear_error_on_return;
  const HpkeKem* kem = FindHpkeKem(args[0].As<v8::Uint32>()->Value());
  if (kem == nullptr) {
    return THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(env, "Unsupported HPKE KEM");
  }
  ArrayBufferOrViewContents<unsigned char> ikm(args[1]);
  const size_t min_length = HpkeKemPrivateKeyLength(*kem);
  if (!CheckInputSize(env, ikm, "ikm")) return;
  if (ikm.size() < min_length) {
    return THROW_ERR_OUT_OF_RANGE(
        env, "The ikm must be at least %zu bytes for this KEM", min_length);
  }
  auto key = HpkeDeriveKeyPair(*kem, View(ikm));
  if (!key) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(env, "HPKE key derivation failed");
  }
  Local<Object> handle;
  if (KeyObjectHandle::Create(env, key).ToLocal(&handle)) {
    args.GetReturnValue().Set(handle);
  }
}

}  // namespace

namespace HPKE {
void Initialize(Environment* env, Local<Object> target) {
  HpkeContextHandle::Initialize(env, target);
  HpkeSealJob::Initialize(env, target);
  HpkeOpenJob::Initialize(env, target);
  SetMethodNoSideEffect(env->context(), target, "hpkeIsSupported", IsSupported);
  SetMethod(env->context(), target, "hpkeDeriveKeyPair", DeriveKeyPair);
}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  HpkeContextHandle::RegisterExternalReferences(registry);
  HpkeSealJob::RegisterExternalReferences(registry);
  HpkeOpenJob::RegisterExternalReferences(registry);
  registry->Register(IsSupported);
  registry->Register(DeriveKeyPair);
}
}  // namespace HPKE

}  // namespace crypto
}  // namespace node
