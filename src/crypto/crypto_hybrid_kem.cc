#include "crypto/crypto_hybrid_kem.h"

#include "crypto/crypto_util.h"
#include "util.h"

#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/obj_mac.h>

#include <array>
#include <cstring>
#include <initializer_list>

namespace node::crypto {

using ncrypto::BignumPointer;
using ncrypto::DataPointer;
using ncrypto::Digest;
using ncrypto::ECKeyPointer;
using ncrypto::ECPointPointer;
using ncrypto::EVPKeyPointer;
using ncrypto::KeyAlgorithm;
using ncrypto::MarkPopErrorOnReturn;

namespace {

constexpr size_t kPqSeedLength = 64;
constexpr size_t kX25519Length = 32;
constexpr size_t kP256Length = 32;
constexpr size_t kP384Length = 48;
constexpr size_t kMlKem768EkLength = 1184;
constexpr size_t kMlKem768CtLength = 1088;
constexpr size_t kMlKem1024EkLength = 1568;
constexpr size_t kMlKem1024CtLength = 1568;
constexpr unsigned char kUncompressedPointPrefix = 0x04;

// Labels from draft-irtf-cfrg-concrete-hybrid-kems-04, Section 4.
constexpr std::string_view kLabelMlKem768P256 = "MLKEM768-P256";
constexpr std::string_view kLabelMlKem768X25519 = "\\.//^\\";
constexpr std::string_view kLabelMlKem1024P384 = "MLKEM1024-P384";

int GroupCurveNid(HybridKemGroup group) {
  switch (group) {
    case HybridKemGroup::kP256:
      return NID_X9_62_prime256v1;
    case HybridKemGroup::kP384:
      return NID_secp384r1;
    case HybridKemGroup::kX25519:
      break;
  }
  return NID_undef;
}

HybridKemKey::Buffer View(const DataPointer& data,
                          size_t offset = 0,
                          size_t length = SIZE_MAX) {
  CHECK_LE(offset, data.size());
  return {data.get<const unsigned char>() + offset,
          std::min(length, data.size() - offset)};
}

HybridKemKey::Buffer Slice(const HybridKemKey::Buffer& data,
                           size_t offset,
                           size_t length = SIZE_MAX) {
  CHECK_LE(offset, data.len);
  return {data.data + offset, std::min(length, data.len - offset)};
}

DataPointer Concat(std::initializer_list<HybridKemKey::Buffer> parts) {
  size_t length = 0;
  for (const auto& part : parts) length += part.len;
  auto out = DataPointer::Alloc(length);
  if (!out) return {};
  auto* dest = out.get<unsigned char>();
  for (const auto& part : parts) {
    if (part.len != 0) memcpy(dest, part.data, part.len);
    dest += part.len;
  }
  return out;
}

DataPointer Shake256(const HybridKemKey::Buffer& input, size_t length) {
  const Digest md = Digest::FromName("SHAKE256");
  if (!md) return {};
  return ncrypto::xofHashDigest(input, md.get(), length);
}

DataPointer Sha3_256(const HybridKemKey::Buffer& input) {
  const Digest md = Digest::FromName("SHA3-256");
  if (!md) return {};
  return ncrypto::hashDigest(input, md.get());
}

// RandomScalar from draft-irtf-cfrg-concrete-hybrid-kems-04, Section 3.1.1.
// Curve25519 uses the bytes as-is. The NIST curves use rejection sampling
// over consecutive scalar-sized chunks of the expanded seed.
DataPointer RandomScalar(const HybridKemAlgorithm& algorithm,
                         const HybridKemKey::Buffer& seed) {
  const size_t scalar_length = algorithm.group_scalar_length();
  if (algorithm.group() == HybridKemGroup::kX25519) {
    if (seed.len < scalar_length) return {};
    return DataPointer::Copy({seed.data, scalar_length});
  }

  auto group =
      ncrypto::ECGroupPointer::NewByCurveName(GroupCurveNid(algorithm.group()));
  if (!group) return {};
  const BIGNUM* order = EC_GROUP_get0_order(group.get());
  if (order == nullptr) return {};

  for (size_t offset = 0; offset + scalar_length <= seed.len;
       offset += scalar_length) {
    BignumPointer value(seed.data + offset, scalar_length);
    if (!value) return {};
    if (!value.isZero() && BN_cmp(value.get(), order) < 0) {
      return DataPointer::Copy({seed.data + offset, scalar_length});
    }
  }
  return {};
}

struct GroupKeyPair {
  EVPKeyPointer key;
  DataPointer element;
};

// Creates the traditional private key for a scalar, along with its encoded
// public element (Exp(g, scalar)).
std::optional<GroupKeyPair> GroupKeyFromScalar(
    const HybridKemAlgorithm& algorithm, const HybridKemKey::Buffer& scalar) {
  if (algorithm.group() == HybridKemGroup::kX25519) {
    auto key = EVPKeyPointer::NewRawPrivate(KeyAlgorithm::X25519, scalar);
    if (!key) return std::nullopt;
    auto element = key.rawPublicKey();
    if (!element || element.size() != algorithm.group_element_length()) {
      return std::nullopt;
    }
    return GroupKeyPair{std::move(key), std::move(element)};
  }

  auto ec_key = ECKeyPointer::NewByCurveName(GroupCurveNid(algorithm.group()));
  if (!ec_key) return std::nullopt;
  const EC_GROUP* group = ec_key.getGroup();
  BignumPointer priv(scalar.data, scalar.len);
  if (!priv || !ec_key.setPrivateKey(priv)) return std::nullopt;
  auto point = ECPointPointer::New(group);
  if (!point || !point.mul(group, priv.get()) || !ec_key.setPublicKey(point)) {
    return std::nullopt;
  }

  auto element = DataPointer::Alloc(algorithm.group_element_length());
  if (!element || EC_POINT_point2oct(group,
                                     point.get(),
                                     POINT_CONVERSION_UNCOMPRESSED,
                                     element.get<unsigned char>(),
                                     element.size(),
                                     nullptr) != element.size()) {
    return std::nullopt;
  }

  auto key = EVPKeyPointer::New();
  if (!key || !key.assign(ec_key)) return std::nullopt;
#if NCRYPTO_USE_BORINGSSL
  ec_key.release();
#endif
  return GroupKeyPair{std::move(key), std::move(element)};
}

// Imports an encoded traditional public element. NIST curve elements must be
// uncompressed points on the curve.
EVPKeyPointer GroupKeyFromElement(const HybridKemAlgorithm& algorithm,
                                  const HybridKemKey::Buffer& element) {
  if (element.len != algorithm.group_element_length()) return {};
  if (algorithm.group() == HybridKemGroup::kX25519) {
    return EVPKeyPointer::NewRawPublic(KeyAlgorithm::X25519, element);
  }

  if (element.data[0] != kUncompressedPointPrefix) return {};
  auto ec_key = ECKeyPointer::NewByCurveName(GroupCurveNid(algorithm.group()));
  if (!ec_key) return {};
  const EC_GROUP* group = ec_key.getGroup();
  auto point = ECPointPointer::New(group);
  if (!point || !point.setFromBuffer(element, group) ||
      !ec_key.setPublicKey(point)) {
    return {};
  }
  auto key = EVPKeyPointer::New();
  if (!key || !key.assign(ec_key)) return {};
#if NCRYPTO_USE_BORINGSSL
  ec_key.release();
#endif
  auto ctx = key.newCtx();
  if (!ctx || !ctx.publicCheck()) return {};
  return key;
}

// The C2PRI combiner from draft-irtf-cfrg-hybrid-kems-12, Section 5.1.3:
// SHA3-256(ss_PQ || ss_T || ct_T || ek_T || label).
DataPointer CombineSharedSecrets(const HybridKemAlgorithm& algorithm,
                                 const HybridKemKey::Buffer& ss_pq,
                                 const HybridKemKey::Buffer& ss_t,
                                 const HybridKemKey::Buffer& ct_t,
                                 const HybridKemKey::Buffer& ek_t) {
  const std::string_view label = algorithm.label();
  auto input = Concat(
      {ss_pq,
       ss_t,
       ct_t,
       ek_t,
       {reinterpret_cast<const unsigned char*>(label.data()), label.size()}});
  if (!input) return {};
  return Sha3_256(View(input));
}

}  // namespace

const HybridKemAlgorithm HybridKemAlgorithm::MLKEM768_P256(
    "MLKEM768-P256",
    "mlkem768-p256",
    &KeyAlgorithm::ML_KEM_768,
    HybridKemGroup::kP256,
    kMlKem768EkLength,
    kMlKem768CtLength,
    1 + 2 * kP256Length,
    kP256Length,
    4 * kP256Length,
    kLabelMlKem768P256);

const HybridKemAlgorithm HybridKemAlgorithm::MLKEM768_X25519(
    "MLKEM768-X25519",
    "mlkem768-x25519",
    &KeyAlgorithm::ML_KEM_768,
    HybridKemGroup::kX25519,
    kMlKem768EkLength,
    kMlKem768CtLength,
    kX25519Length,
    kX25519Length,
    kX25519Length,
    kLabelMlKem768X25519);

const HybridKemAlgorithm HybridKemAlgorithm::MLKEM1024_P384(
    "MLKEM1024-P384",
    "mlkem1024-p384",
    &KeyAlgorithm::ML_KEM_1024,
    HybridKemGroup::kP384,
    kMlKem1024EkLength,
    kMlKem1024CtLength,
    1 + 2 * kP384Length,
    kP384Length,
    kP384Length,
    kLabelMlKem1024P384);

namespace {
constexpr std::array<const HybridKemAlgorithm*, 3> kHybridKemAlgorithms = {
    &HybridKemAlgorithm::MLKEM768_P256,
    &HybridKemAlgorithm::MLKEM768_X25519,
    &HybridKemAlgorithm::MLKEM1024_P384,
};
}  // namespace

const HybridKemAlgorithm* HybridKemAlgorithm::FromName(std::string_view name) {
  for (const auto* algorithm : kHybridKemAlgorithms) {
    if (name == algorithm->name()) return algorithm;
  }
  return nullptr;
}

const HybridKemAlgorithm* HybridKemAlgorithm::FromKeyTypeName(
    std::string_view name) {
  for (const auto* algorithm : kHybridKemAlgorithms) {
    if (name == algorithm->key_type_name()) return algorithm;
  }
  return nullptr;
}

bool HybridKemAlgorithm::IsAvailable() const {
  MarkPopErrorOnReturn mark_pop_error_on_return;
  // The hybrid combiners are not FIPS-approved. Match Web Crypto, which does
  // not offer these algorithms in FIPS mode either, even though the component
  // algorithms of MLKEM768-P256 and MLKEM1024-P384 are available.
  if (IsFipsEnabled()) return false;
  // The NIST curves are always available, but X25519 is not with every
  // provider.
  if (group_ == HybridKemGroup::kX25519 &&
      !KeyAlgorithm::X25519.isAvailable()) {
    return false;
  }
  return pq_->isAvailable() && IsDigestAvailable("SHA3-256") &&
         IsDigestAvailable("SHAKE256");
}

HybridKemKey::HybridKemKey(const HybridKemAlgorithm& algorithm,
                           EVPKeyPointer&& pq_key,
                           EVPKeyPointer&& group_key,
                           DataPointer&& public_key,
                           DataPointer&& seed)
    : algorithm_(algorithm),
      pq_key_(std::move(pq_key)),
      group_key_(std::move(group_key)),
      public_key_(std::move(public_key)),
      seed_(std::move(seed)) {
  CHECK(pq_key_);
  CHECK(group_key_);
  CHECK_EQ(public_key_.size(), algorithm_.encapsulation_key_length());
  CHECK_IMPLIES(seed_, seed_.size() == HybridKemAlgorithm::kSeedLength);
}

std::unique_ptr<HybridKemKey> HybridKemKey::FromSeed(
    const HybridKemAlgorithm& algorithm, const Buffer& seed) {
  MarkPopErrorOnReturn mark_pop_error_on_return;
  if (seed.len != HybridKemAlgorithm::kSeedLength) return {};

  // DeriveKeyPair(seed): SHAKE256 expands the seed into seed_PQ and the
  // bytes from which the traditional scalar is sampled.
  // https://www.ietf.org/archive/id/draft-irtf-cfrg-concrete-hybrid-kems-04.html#section-4.1
  auto expanded = Shake256(seed, kPqSeedLength + algorithm.group_seed_length());
  if (!expanded) return {};

  auto pq_key = EVPKeyPointer::NewRawSeed(algorithm.pq_algorithm(),
                                          View(expanded, 0, kPqSeedLength));
  if (!pq_key) return {};

  auto scalar = RandomScalar(algorithm, View(expanded, kPqSeedLength));
  if (!scalar) return {};
  auto group = GroupKeyFromScalar(algorithm, View(scalar));
  if (!group) return {};

  auto pq_public_key = pq_key.rawPublicKey();
  if (!pq_public_key ||
      pq_public_key.size() != algorithm.pq_encapsulation_key_length()) {
    return {};
  }
  auto public_key = Concat({View(pq_public_key), View(group->element)});
  auto seed_copy = DataPointer::Copy({seed.data, seed.len});
  if (!public_key || !seed_copy) return {};

  return std::make_unique<HybridKemKey>(algorithm,
                                        std::move(pq_key),
                                        std::move(group->key),
                                        std::move(public_key),
                                        std::move(seed_copy));
}

std::unique_ptr<HybridKemKey> HybridKemKey::FromPublicKey(
    const HybridKemAlgorithm& algorithm, const Buffer& encapsulation_key) {
  MarkPopErrorOnReturn mark_pop_error_on_return;
  if (encapsulation_key.len != algorithm.encapsulation_key_length()) return {};

  const size_t pq_length = algorithm.pq_encapsulation_key_length();
  auto pq_key = EVPKeyPointer::NewRawPublic(
      algorithm.pq_algorithm(), Slice(encapsulation_key, 0, pq_length));
  if (!pq_key) return {};
  auto group_key =
      GroupKeyFromElement(algorithm, Slice(encapsulation_key, pq_length));
  if (!group_key) return {};

  auto public_key =
      DataPointer::Copy({encapsulation_key.data, encapsulation_key.len});
  if (!public_key) return {};
  return std::make_unique<HybridKemKey>(algorithm,
                                        std::move(pq_key),
                                        std::move(group_key),
                                        std::move(public_key),
                                        DataPointer());
}

std::unique_ptr<HybridKemKey> HybridKemKey::Generate(
    const HybridKemAlgorithm& algorithm) {
  std::array<unsigned char, HybridKemAlgorithm::kSeedLength> seed;
  if (!ncrypto::CSPRNG(seed.data(), seed.size())) return {};
  auto key = FromSeed(algorithm, {seed.data(), seed.size()});
  OPENSSL_cleanse(seed.data(), seed.size());
  return key;
}

HybridKemKey::Buffer HybridKemKey::seed() const {
  CHECK(seed_);
  return View(seed_);
}

HybridKemKey::Buffer HybridKemKey::public_key() const {
  return View(public_key_);
}

HybridKemKey::Buffer HybridKemKey::group_public_key() const {
  return View(public_key_, algorithm_.pq_encapsulation_key_length());
}

std::optional<ncrypto::KEM::EncapsulateResult> HybridKemKey::Encapsulate()
    const {
  MarkPopErrorOnReturn mark_pop_error_on_return;
  auto pq = ncrypto::KEM::Encapsulate(pq_key_);
  if (!pq || pq->ciphertext.size() != algorithm_.pq_ciphertext_length()) {
    return std::nullopt;
  }

  // The ephemeral traditional key pair: sk_E = RandomScalar(random bytes)
  // and ct_T = Exp(g, sk_E).
  auto random = DataPointer::Alloc(algorithm_.group_seed_length());
  if (!random || !ncrypto::CSPRNG(random.get<unsigned char>(), random.size())) {
    return std::nullopt;
  }
  auto scalar = RandomScalar(algorithm_, View(random));
  if (!scalar) return std::nullopt;
  auto ephemeral = GroupKeyFromScalar(algorithm_, View(scalar));
  if (!ephemeral) return std::nullopt;

  auto ss_t = ncrypto::DHPointer::stateless(ephemeral->key, group_key_);
  if (!ss_t) return std::nullopt;

  auto shared_key = CombineSharedSecrets(algorithm_,
                                         View(pq->shared_key),
                                         View(ss_t),
                                         View(ephemeral->element),
                                         group_public_key());
  auto ciphertext = Concat({View(pq->ciphertext), View(ephemeral->element)});
  if (!shared_key || !ciphertext) return std::nullopt;
  return ncrypto::KEM::EncapsulateResult(std::move(ciphertext),
                                         std::move(shared_key));
}

DataPointer HybridKemKey::Decapsulate(const Buffer& ciphertext) const {
  CHECK(has_seed());
  MarkPopErrorOnReturn mark_pop_error_on_return;
  if (ciphertext.len != algorithm_.ciphertext_length()) return {};

  const size_t pq_length = algorithm_.pq_ciphertext_length();
  const Buffer ct_t = Slice(ciphertext, pq_length);
  auto peer = GroupKeyFromElement(algorithm_, ct_t);
  if (!peer) return {};

  auto ss_pq = ncrypto::KEM::Decapsulate(pq_key_, {ciphertext.data, pq_length});
  if (!ss_pq) return {};
  auto ss_t = ncrypto::DHPointer::stateless(group_key_, peer);
  if (!ss_t) return {};

  return CombineSharedSecrets(
      algorithm_, View(ss_pq), View(ss_t), ct_t, group_public_key());
}

bool HybridKemKey::PublicKeyEquals(const HybridKemKey& other) const {
  return &algorithm_ == &other.algorithm_ &&
         public_key_.size() == other.public_key_.size() &&
         CRYPTO_memcmp(public_key_.get(),
                       other.public_key_.get(),
                       public_key_.size()) == 0;
}

bool HybridKemKey::PrivateKeyEquals(const HybridKemKey& other) const {
  CHECK(has_seed());
  CHECK(other.has_seed());
  return PublicKeyEquals(other) &&
         CRYPTO_memcmp(seed_.get(), other.seed_.get(), seed_.size()) == 0;
}

size_t HybridKemKey::SizeInBytes() const {
  return sizeof(*this) + public_key_.size() + seed_.size();
}

}  // namespace node::crypto
