// Copyright 2026 The Abseil Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/random/internal/chacha_impl.h"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ostream>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/config.h"
#include "absl/strings/escaping.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace random_internal {
namespace chacha_internal {

void PrintTo(const Implementation& impl, std::ostream* os);

void PrintTo(const Implementation& impl, std::ostream* os) {
  *os << impl.name << " (" << impl.parallel_blocks << " blocks)";
}

namespace {

using ::testing::AnyOf;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::ValuesIn;

constexpr char kZeroKey[] =
    "0000000000000000000000000000000000000000000000000000000000000000";
constexpr char kZeroNonce[] = "0000000000000000";
constexpr char kSequentialKey[] =
    "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";

// Blocks 0 and 1 for the zero key and nonce: RFC 8439 appendix A.1 (20 rounds)
// and draft-strombergson-chacha-test-vectors TC1 (8 and 12 rounds).
constexpr char kZeroKeyChaCha8[] =
    "3e00ef2f895f40d67f5bb8e81f09a5a12c840ec3ce9a7f3b181be188ef711a1e"
    "984ce172b9216f419f445367456d5619314a42a3da86b001387bfdb80e0cfe42"
    "d2aefa0deaa5c151bf0adb6c01f2a5adc0fd581259f9a2aadcf20f8fd566a26b"
    "5032ec38bbc5da98ee0c6f568b872a65a08abf251deb21bb4b56e5d8821e68aa";
constexpr char kZeroKeyChaCha12[] =
    "9bf49a6a0755f953811fce125f2683d50429c3bb49e074147e0089a52eae155f"
    "0564f879d27ae3c02ce82834acfa8c793a629f2ca0de6919610be82f411326be"
    "0bd58841203e74fe86fc71338ce0173dc628ebb719bdcbcc151585214cc089b4"
    "42258dcda14cf111c602b8971b8cc843e91e46ca905151c02744a6b017e69316";
constexpr char kZeroKeyChaCha20[] =
    "76b8e0ada0f13d90405d6ae55386bd28bdd219b8a08ded1aa836efcc8b770dc7"
    "da41597c5157488d7724e03fb8d84a376a43b8f41518a11cc387b669b2ee6586"
    "9f07e7be5551387a98ba977c732d080dcb0f29a048e3656912c6533e32ee7aed"
    "29b721769ce64e43d57133b074d839d531ed1f28510afb45ace10a1f4b794d6f";

std::string ToHex(absl::Span<const unsigned char> bytes) {
  return absl::BytesToHexString(absl::string_view(
      reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

void DecodeKeyAndNonce(absl::string_view key_hex, absl::string_view nonce_hex,
                       uint32_t (&key)[kKeyWords],
                       uint32_t (&nonce)[kNonceWords]) {
  std::string key_bytes;
  std::string nonce_bytes;
  if (!absl::HexStringToBytes(key_hex, &key_bytes) ||
      key_bytes.size() != kKeyBytes ||
      !absl::HexStringToBytes(nonce_hex, &nonce_bytes) ||
      nonce_bytes.size() != 4 * kNonceWords) {
    std::abort();
  }
  auto load_le32 = [](const char* p) {
    return uint32_t{static_cast<unsigned char>(p[0])} |
           (uint32_t{static_cast<unsigned char>(p[1])} << 8) |
           (uint32_t{static_cast<unsigned char>(p[2])} << 16) |
           (uint32_t{static_cast<unsigned char>(p[3])} << 24);
  };
  for (size_t i = 0; i < kKeyWords; ++i) {
    key[i] = load_le32(key_bytes.data() + 4 * i);
  }
  for (size_t i = 0; i < kNonceWords; ++i) {
    nonce[i] = load_le32(nonce_bytes.data() + 4 * i);
  }
}

const Implementation& Reference() { return SupportedImplementations().back(); }

const Implementation& Best() { return SupportedImplementations().front(); }

std::vector<unsigned char> BlockBytes(const Implementation& implementation,
                                      size_t rounds, uint64_t counter,
                                      size_t num_blocks) {
  static constexpr uint32_t kKey[kKeyWords] = {
      0x243f6a88, 0x85a308d3, 0x13198a2e, 0x03707344,
      0xa4093822, 0x299f31d0, 0x082efa98, 0xec4e6c89};
  static constexpr uint32_t kNonce[kNonceWords] = {0x452821e6, 0x38d01377};
  std::vector<unsigned char> out(num_blocks * kBlockBytes);
  implementation.generate_blocks(kKey, kNonce, counter, rounds, num_blocks,
                                 out.data());
  return out;
}

// Generates whole batches of 16 blocks so every lane of up to 16-wide SIMD
// implementations is exercised at each byte offset.
std::string BytesAt(const Implementation& implementation, size_t rounds,
                    absl::string_view key_hex, absl::string_view nonce_hex,
                    uint64_t byte_offset, size_t num_bytes) {
  uint32_t key[kKeyWords];
  uint32_t nonce[kNonceWords];
  DecodeKeyAndNonce(key_hex, nonce_hex, key, nonce);

  constexpr size_t kBatchBlocks = 16;
  constexpr size_t kBatchBytes = kBatchBlocks * kBlockBytes;
  const uint64_t first_block =
      byte_offset / kBlockBytes / kBatchBlocks * kBatchBlocks;
  const size_t skip =
      static_cast<size_t>(byte_offset - first_block * kBlockBytes);
  const size_t num_batches = (skip + num_bytes + kBatchBytes - 1) / kBatchBytes;
  std::vector<unsigned char> bytes(num_batches * kBatchBytes);
  for (size_t batch = 0; batch < num_batches; ++batch) {
    implementation.generate_blocks(
        key, nonce, first_block + batch * kBatchBlocks, rounds, kBatchBlocks,
        bytes.data() + batch * kBatchBytes);
  }
  return ToHex(absl::MakeConstSpan(bytes).subspan(skip, num_bytes));
}

TEST(ChaChaImplTest, SupportedImplementationsAreListedFromFastestToScalar) {
  std::vector<size_t> widths;
  for (const Implementation& implementation : SupportedImplementations()) {
    widths.push_back(implementation.parallel_blocks);
  }
  EXPECT_THAT(Reference().name, Eq(absl::string_view("scalar")));
  EXPECT_THAT(widths,
              AnyOf(ElementsAre(1), ElementsAre(4, 1), ElementsAre(4, 4, 1),
                    ElementsAre(8, 4, 1), ElementsAre(16, 8, 4, 1)));
}

TEST(ChaChaImplTest, DispatchedGenerateBlocksMatchesFastestImplementation) {
  static constexpr uint32_t kKey[kKeyWords] = {1, 2, 3, 4, 5, 6, 7, 8};
  static constexpr uint32_t kNonce[kNonceWords] = {9, 10};
  std::vector<unsigned char> dispatched(19 * kBlockBytes);
  std::vector<unsigned char> best(19 * kBlockBytes);
  GenerateBlocks(kKey, kNonce, 0xfffffff8ULL, 20, absl::MakeSpan(dispatched));
  Best().generate_blocks(kKey, kNonce, 0xfffffff8ULL, 20, 19, best.data());
  EXPECT_THAT(dispatched, ElementsAreArray(best));

  // Empty output span is a valid zero-block no-op.
  GenerateBlocks(kKey, kNonce, 0, 20, absl::Span<unsigned char>());
}

TEST(ChaChaImplTest, FkeRefillAndRekeyRotatesKeyAndWipesKeyPrefix) {
  for (const size_t num_blocks : {size_t{1}, size_t{5}, size_t{16}}) {
    uint32_t key[kKeyWords];
    uint32_t nonce[kNonceWords];
    DecodeKeyAndNonce(kSequentialKey, kZeroNonce, key, nonce);

    const size_t num_bytes = num_blocks * kBlockBytes;
    std::vector<unsigned char> storage(num_bytes, 0x5a);

    // Reference: 3 chained Bernstein FKE refills.
    uint32_t ref_key[kKeyWords];
    std::memcpy(ref_key, key, sizeof(key));
    for (int iter = 0; iter < 3; ++iter) {
      std::vector<unsigned char> expected(num_bytes);
      Reference().generate_blocks(ref_key, nonce, 0, 20, num_blocks,
                                  expected.data());
      uint32_t expected_next_key[kKeyWords];
      for (size_t i = 0; i < kKeyWords; ++i) {
        expected_next_key[i] = uint32_t{expected[4 * i]} |
                               (uint32_t{expected[4 * i + 1]} << 8) |
                               (uint32_t{expected[4 * i + 2]} << 16) |
                               (uint32_t{expected[4 * i + 3]} << 24);
      }

      FkeRefillAndRekey(key, 20, absl::MakeSpan(storage));
      EXPECT_THAT(key, ElementsAreArray(expected_next_key));
      EXPECT_THAT(absl::MakeConstSpan(storage).subspan(0, kKeyBytes),
                  Each(Eq(0)));
      EXPECT_THAT(
          absl::MakeConstSpan(storage).subspan(kKeyBytes),
          ElementsAreArray(absl::MakeConstSpan(expected).subspan(kKeyBytes)));

      std::memcpy(ref_key, expected_next_key, sizeof(ref_key));
    }
  }
}

#if GTEST_HAS_DEATH_TEST
TEST(ChaChaImplDeathTest, GenerateBlocksRejectsInvalidArguments) {
  static constexpr uint32_t kKey[kKeyWords] = {1, 2, 3, 4, 5, 6, 7, 8};
  static constexpr uint32_t kNonce[kNonceWords] = {9, 10};
  std::vector<unsigned char> out(2 * kBlockBytes, 0);
  EXPECT_DEATH(GenerateBlocks(kKey, kNonce, 0, 20,
                              absl::MakeSpan(out).first(kBlockBytes - 1)),
               "");
  EXPECT_DEATH(GenerateBlocks(kKey, kNonce, 0, 20,
                              absl::MakeSpan(out).first(kBlockBytes + 1)),
               "");
  EXPECT_DEATH(
      GenerateBlocks(kKey, kNonce, 0, 20,
                     absl::Span<unsigned char>(nullptr, kBlockBytes)),
      "");
  for (const size_t bad_rounds : {size_t{0}, size_t{1}, size_t{19}}) {
    EXPECT_DEATH(GenerateBlocks(kKey, kNonce, 0, bad_rounds,
                                absl::MakeSpan(out)),
                 "");
  }
}

TEST(ChaChaImplDeathTest, FkeRefillAndRekeyRejectsInvalidArguments) {
  uint32_t key[kKeyWords] = {1, 2, 3, 4, 5, 6, 7, 8};
  std::vector<unsigned char> storage(2 * kBlockBytes, 0);
  EXPECT_DEATH(FkeRefillAndRekey(key, 20, absl::Span<unsigned char>()), "");
  EXPECT_DEATH(FkeRefillAndRekey(key, 20,
                                 absl::MakeSpan(storage).first(kBlockBytes - 1)),
               "");
  EXPECT_DEATH(FkeRefillAndRekey(key, 20,
                                 absl::MakeSpan(storage).first(kBlockBytes + 1)),
               "");
  EXPECT_DEATH(
      FkeRefillAndRekey(key, 20,
                        absl::Span<unsigned char>(nullptr, kBlockBytes)),
      "");
  for (const size_t bad_rounds : {size_t{0}, size_t{1}, size_t{19}}) {
    EXPECT_DEATH(FkeRefillAndRekey(key, bad_rounds, absl::MakeSpan(storage)),
                 "");
  }
}
#endif

TEST(ChaChaImplTest, WipeBytesZeroizesStorage) {
  std::vector<unsigned char> data(64, 0xa5);
  WipeBytes(data.data(), 0);
  EXPECT_THAT(data, Each(Eq(0xa5)));
  WipeBytes(data.data(), data.size());
  EXPECT_THAT(data, Each(Eq(0)));
}

class ChaChaImplBackendTest : public testing::TestWithParam<Implementation> {};

TEST_P(ChaChaImplBackendTest, MatchesPublishedZeroKeyVectors) {
  const Implementation& implementation = GetParam();
  EXPECT_THAT(BytesAt(implementation, 8, kZeroKey, kZeroNonce, 0, 128),
              Eq(kZeroKeyChaCha8));
  EXPECT_THAT(BytesAt(implementation, 12, kZeroKey, kZeroNonce, 0, 128),
              Eq(kZeroKeyChaCha12));
  EXPECT_THAT(BytesAt(implementation, 20, kZeroKey, kZeroNonce, 0, 128),
              Eq(kZeroKeyChaCha20));
}

// Published non-zero key/nonce vectors from
// draft-strombergson-chacha-test-vectors (TC2, TC3, TC4) for 8, 12, and 20
// rounds, ensuring non-zero key and nonce loading is validated against standard
// published vectors across all round counts.
TEST_P(ChaChaImplBackendTest, MatchesPublishedNonZeroKeyVectors) {
  const Implementation& implementation = GetParam();
  constexpr char kSingleBitKey[] =
      "0100000000000000000000000000000000000000000000000000000000000000";
  constexpr char kSingleBitNonce[] = "0100000000000000";
  constexpr char kAllOnesKey[] =
      "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
  constexpr char kAllOnesNonce[] = "ffffffffffffffff";

  // TC2: Single bit in key set, all-zero nonce.
  EXPECT_THAT(
      BytesAt(implementation, 8, kSingleBitKey, kZeroNonce, 0, 64),
      Eq("cf5ee9a0494aa9613e05d5ed725b804b12f4a465ee635acc3a311de8740489ea"
         "289d04f43c7518db56eb4433e498a1238cd8464d3763ddbb9222ee3bd8fae3c8"));
  EXPECT_THAT(
      BytesAt(implementation, 12, kSingleBitKey, kZeroNonce, 0, 64),
      Eq("12056e595d56b0f6eef090f0cd25a20949248c2790525d0f930218ff0b4ddd10"
         "a6002239d9a454e29e107a7d06fefdfef0210feba044f9f29b1772c960dc29c0"));
  EXPECT_THAT(
      BytesAt(implementation, 20, kSingleBitKey, kZeroNonce, 0, 128),
      Eq("c5d30a7ce1ec119378c84f487d775a8542f13ece238a9455e8229e888de85bbd"
         "29eb63d0a17a5b999b52da22be4023eb07620a54f6fa6ad8737b71eb0464dac0"
         "10f656e6d1fd55053e50c4875c9930a33f6d0263bd14dfd6ab8c70521c19338b"
         "2308b95cf8d0bb7d202d2102780ea3528f1cb48560f76b20f382b942500fceac"));

  // TC3: All-zero key, single bit in nonce set.
  EXPECT_THAT(
      BytesAt(implementation, 8, kZeroKey, kSingleBitNonce, 0, 64),
      Eq("2b8f4bb3798306ca5130d47c4f8d4ed13aa0edccc1be6942090faeeca0d7599b"
         "7ff0fe616bb25aa0153ad6fdc88b954903c22426d478b97b22b8f9b1db00cf06"));
  EXPECT_THAT(
      BytesAt(implementation, 12, kZeroKey, kSingleBitNonce, 0, 64),
      Eq("64b8bdf87b828c4b6dbaf7ef698de03df8b33f635714418f9836ade59be12969"
         "46c953a0f38ecffc9ecb98e81d5d99a5edfc8f9a0a45b9e41ef3b31f028f1d0f"));
  EXPECT_THAT(
      BytesAt(implementation, 20, kZeroKey, kSingleBitNonce, 0, 128),
      Eq("ef3fdfd6c61578fbf5cf35bd3dd33b8009631634d21e42ac33960bd138e50d32"
         "111e4caf237ee53ca8ad6426194a88545ddc497a0b466e7d6bbdb0041b2f586b"
         "5305e5e44aff19b235936144675efbe4409eb7e8e5f1430f5f5836aeb49bb532"
         "8b017c4b9dc11f8a03863fa803dc71d5726b2b6b31aa32708afe5af1d6b69058"));

  // TC4: All bits set in both key and nonce.
  EXPECT_THAT(
      BytesAt(implementation, 8, kAllOnesKey, kAllOnesNonce, 0, 64),
      Eq("e163bbf8c9a739d18925ee8362dad2cdc973df05225afb2aa26396f2a9849a4a"
         "445e0547d31c1623c537df4ba85c70a9884a35bcbf3dfab077e98b0f68135f54"));
  EXPECT_THAT(
      BytesAt(implementation, 12, kAllOnesKey, kAllOnesNonce, 0, 64),
      Eq("04bf88dae8e47a228fa47b7e6379434ba664a7d28f4dab84e5f8b464add20c3a"
         "caa69c5ab221a23a57eb5f345c96f4d1322d0a2ff7a9cd43401cd536639a615a"));
  EXPECT_THAT(
      BytesAt(implementation, 20, kAllOnesKey, kAllOnesNonce, 0, 128),
      Eq("d9bf3f6bce6ed0b54254557767fb57443dd4778911b606055c39cc25e674b836"
         "3feabc57fde54f790c52c8ae43240b79d49042b777bfd6cb80e931270b7f50eb"
         "5bac2acd86a836c5dc98c116c1217ec31d3a63a9451319f097f3b4d6dab07787"
         "19477d24d24b403a12241d7cca064f790f1d51ccaff6b1667d4bbca1958c4306"));
}

TEST_P(ChaChaImplBackendTest, MatchesRfc8439Vectors) {
  const Implementation& implementation = GetParam();
  uint32_t key[kKeyWords];
  uint32_t nonce[kNonceWords];
  DecodeKeyAndNonce(kSequentialKey, "0000004a00000000", key, nonce);
  // RFC 8439 section 2.3.2: block counter 1 and 96-bit nonce
  // 00:00:00:09:00:00:00:4a:00:00:00:00. In DJB's 64-bit counter + 64-bit
  // nonce layout, the first RFC nonce word occupies the high 32 bits of the
  // 64-bit counter (0x0900000000000001).
  unsigned char block[kBlockBytes];
  implementation.generate_blocks(key, nonce, 0x0900000000000001ULL, 20, 1,
                                 block);
  EXPECT_THAT(
      ToHex(block),
      Eq("10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
         "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e"));

  // RFC 8439 section 2.4.2: first keystream block (block counter 1, nonce
  // 00:00:00:00:00:00:00:4a:00:00:00:00).
  EXPECT_THAT(
      BytesAt(implementation, 20, kSequentialKey, "0000004a00000000", 64, 64),
      Eq("224f51f3401bd9e12fde276fb8631ded8c131f823d2c06e27e4fcaec9ef3cf78"
         "8a3b0aa372600a92b57974cded2b9334794cba40c63e34cdea212c4cf07d41b7"));
}

// Covers all SIMD widths (16, 8, 4), scalar remainders, unaligned destinations,
// non-standard even round counts, and exact 32-bit and 64-bit counter carries.
TEST_P(ChaChaImplBackendTest, MatchesScalarReference) {
  const Implementation& implementation = GetParam();
  EXPECT_THAT(BlockBytes(implementation, 20, 0, 0),
              ElementsAreArray(BlockBytes(Reference(), 20, 0, 0)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0, 1),
              ElementsAreArray(BlockBytes(Reference(), 20, 0, 1)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0, 3),
              ElementsAreArray(BlockBytes(Reference(), 20, 0, 3)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0, 5),
              ElementsAreArray(BlockBytes(Reference(), 20, 0, 5)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0, 9),
              ElementsAreArray(BlockBytes(Reference(), 20, 0, 9)));
  EXPECT_THAT(BlockBytes(implementation, 2, 0, 17),
              ElementsAreArray(BlockBytes(Reference(), 2, 0, 17)));
  EXPECT_THAT(BlockBytes(implementation, 4, 3, 19),
              ElementsAreArray(BlockBytes(Reference(), 4, 3, 19)));
  EXPECT_THAT(BlockBytes(implementation, 8, 0, 35),
              ElementsAreArray(BlockBytes(Reference(), 8, 0, 35)));
  EXPECT_THAT(BlockBytes(implementation, 10, 7, 29),
              ElementsAreArray(BlockBytes(Reference(), 10, 7, 29)));
  EXPECT_THAT(BlockBytes(implementation, 12, 0xfffffff8, 35),
              ElementsAreArray(BlockBytes(Reference(), 12, 0xfffffff8, 35)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0xfffffff0, 35),
              ElementsAreArray(BlockBytes(Reference(), 20, 0xfffffff0, 35)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0xfffffff9, 35),
              ElementsAreArray(BlockBytes(Reference(), 20, 0xfffffff9, 35)));
  EXPECT_THAT(BlockBytes(implementation, 20, 0xfffffffe, 19),
              ElementsAreArray(BlockBytes(Reference(), 20, 0xfffffffe, 19)));
  EXPECT_THAT(
      BlockBytes(implementation, 20, 0xfffffffffffffff9, 35),
      ElementsAreArray(BlockBytes(Reference(), 20, 0xfffffffffffffff9, 35)));
  EXPECT_THAT(
      BlockBytes(implementation, 20, 0x123456789abcdef0, 13),
      ElementsAreArray(BlockBytes(Reference(), 20, 0x123456789abcdef0, 13)));

  // Unaligned destination buffer (odd byte offset).
  static constexpr uint32_t kKey[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  static constexpr uint32_t kNonce[2] = {9, 10};
  std::vector<unsigned char> unaligned(19 * kBlockBytes + 3);
  std::vector<unsigned char> ref(19 * kBlockBytes);
  implementation.generate_blocks(kKey, kNonce, 5, 20, 19, unaligned.data() + 3);
  Reference().generate_blocks(kKey, kNonce, 5, 20, 19, ref.data());
  EXPECT_THAT(absl::MakeConstSpan(unaligned).subspan(3), ElementsAreArray(ref));
}

TEST_P(ChaChaImplBackendTest, IgnoresZeroBlocksAndInvalidRoundCounts) {
  const Implementation& implementation = GetParam();
  static constexpr uint32_t kKey[kKeyWords] = {1, 2, 3, 4, 5, 6, 7, 8};
  static constexpr uint32_t kNonce[kNonceWords] = {9, 10};
  std::vector<unsigned char> out(4 * kBlockBytes, 0xa5);
  implementation.generate_blocks(kKey, kNonce, 0, 20, 0, out.data());
  EXPECT_THAT(out, Each(Eq(0xa5)));
  implementation.generate_blocks(kKey, kNonce, 0, 0, 4, out.data());
  EXPECT_THAT(out, Each(Eq(0xa5)));
  implementation.generate_blocks(kKey, kNonce, 0, 19, 4, out.data());
  EXPECT_THAT(out, Each(Eq(0xa5)));
}

// The expected values in the three tests below were computed with an
// independent Python implementation of ChaCha, which was itself checked against
// OpenSSL for 20 rounds. The offsets cover positions within a batch, carries
// into the high 32-bit counter word (offsets near 2^38 bytes), and offsets
// beyond 2^63 bytes.
TEST_P(ChaChaImplBackendTest, ChaCha8MatchesReferenceAtRandomOffsets) {
  const Implementation& implementation = GetParam();
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "54d484717e44bd95eb1ce684b446f7621c452d4bb86904b8d64d8236a56b1eb6",
          "9dd29923972ce16a", 0x0, 32),
      Eq("cd32c41ea712bc78f74e76636193dcd1bfa21f8afb958b610e96793bbd14d5c9"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "6ba02b1badc87aec719fb1f5a9a1a46c70cd482290fc36dc2be552203c4c0f4f",
          "0703b037dfbd00e5", 0x3c, 32),
      Eq("67d96489e8583e2896bb3b89c34e2875068ef7fba703cdfc40aa1c076feb6a19"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "76618e77ca140e5e03c02eda4c05a554f5a61f2854513a95f96745a8a7700a8c",
          "3bcf834cbf739a16", 0x1c0, 32),
      Eq("9f9c076160bfbc54060270de4f4393865e7332ef1f394cd979bb5c2efb6b053e"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "a3df8e4cd917b30d272ec01d8ad71eb7cefb8e5832e29a9362c744e8d29059c8",
          "e764c166aa1e575e", 0x1f4, 32),
      Eq("7e1e6e39490e3a36c0c72b360ff9e8dbd302dad2eac4070ae22ccf446f31da4a"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "40c09750b26dec60cf2b99b017f8f65d76415c5e484cf803d342a9c66c843f8c",
          "f58fd396c0d8a93d", 0x200, 32),
      Eq("f36c724cc925f8d8188afb73154d7d5802d76f2b52691fd7cb153f1407c49de2"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "7714665a0cf3f93a2e1fd96e22c9c07ebb97ed0d9c91a2baf294e96b90c9055e",
          "d202470b5faae49c", 0x3fd, 32),
      Eq("1682c8b2bff0e28daa3745f19540ee672835a20c5c96c037efa1acc837fc1a7c"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "7c3827de1eec1b85db732a868707d050511538d4d326c57a9f328275cd9c8d7a",
          "6ffa80fce0020662", 0x3fffffff03, 32),
      Eq("a3d4b94c23cb729928575e1a0fb6629b4f885cbc3229b860ede5317d7aed9238"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "068cd24591580c67a7c486a3467eda5ed787e20034cbe1bcc27a6b9348bbeeba",
          "8ad610f99fb89275", 0x3ffffffff8, 32),
      Eq("fc06c0ff1ebb070aa463b9bdef91e96882d3d035f9df9cc95ca4bdd66a7a1f5a"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "0c7fff099cd93484616daf4ef72fcca98412aef0a610241bc5a21834d7824794",
          "673da32b44a674c0", 0x123456789abcde8, 32),
      Eq("9adf94fa3479d47ce8609e3468fd9579f1a69182e5ba85aef5fbb67d76bfbbc2"));
  EXPECT_THAT(
      BytesAt(
          implementation, 8,
          "675dabd2c7791310751380278095cfde8a8af2c9bbcf3b54eed36548a79359b8",
          "e94b365679cc846d", 0x8000000000001010, 32),
      Eq("1c0eaea97b15b20b48d54cd2027898b4737bd8ce4d0c5b378bbdbb61038af6ea"));
}

TEST_P(ChaChaImplBackendTest, ChaCha12MatchesReferenceAtRandomOffsets) {
  const Implementation& implementation = GetParam();
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "cf19412179ed0b06d3b5dc0b72bd2ffe73a1fdc7b759f97f55eb334282869404",
          "d2f9b146fdf4e9b1", 0x0, 32),
      Eq("15f6090ef013d6ed9e29638a5baf8f30b2f821e7277cb6ea59e2ee4217f6ae99"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "59cefc12715fcd2ca4ec38b9f31b7b033bdb32ec3acd04146be3060f8dfc10e9",
          "995a6346dae53a60", 0x3c, 32),
      Eq("cc28b9994d6676fd017654c2553737a960ad39789ac20fa3315c638f1963f163"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "cb8fde3d2339a0bd68eb68fbf56aaed4b2266d9f5d67ba4fc192970d6416395b",
          "af1c308d54eb5f0d", 0x1c0, 32),
      Eq("3e09a6a8aab9364ecc7cd40003a50afd65f1ed98fc89c0a847244595a51e5b33"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "feb6aa22c38d94e862dbe61e39d7eeede7e82208e091095d488d22024cdec337",
          "2988842a85ea218b", 0x1f4, 32),
      Eq("0ff3070fc26ad11fcb230a0d3b8adc5cc0aa0eb5622d2bd58d9ada00a82478c8"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "06ce4603dbcdc07ac14a628aa9c099c139df8adf9f237d62f152eba824c3a84c",
          "873cd0ed0e35b688", 0x200, 32),
      Eq("0bba113680fc799c5099c2122bf878e501aa00b739f2ffe61f381e293d6e603b"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "c4aaf6eee818fbd9ea85f48043bc956853de188fd82d57f75f293eb9533b6253",
          "a98b605275468195", 0x3fd, 32),
      Eq("52b3f7a99c3f97fcc7a3315cc6c83b075da8a9808ead2025f628c7b933da75f1"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "2667887695f4990966d3af1a81a8e5dd7af5018abb43b319b8eaa8f910e90710",
          "5901205e2b181865", 0x3fffffff03, 32),
      Eq("5634faf433810dfa5ff48657dd0e95829875da253715650bc2d7d9f8ab097a3e"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "f6674a721a92d3e41db3213e7d5a22a95464e6541abe36294dffe5c600605c0e",
          "ef6257d747196a9e", 0x3ffffffff8, 32),
      Eq("689858802b0328eb2eb3f6770c3cba844dde0366738b932f6593ebd271c6a718"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "c2725be1d06b80c414e376bf38dca85402132d7e2d8f5ca4e756916b5e9a4649",
          "40b2e5e5590f03fe", 0x123456789abcde8, 32),
      Eq("f836152357b4fb35e8b2abe40204fd9c4650410d7cfb119af8c159dc4d4b29c7"));
  EXPECT_THAT(
      BytesAt(
          implementation, 12,
          "0d9fece45f519bcb0460c4a56744eb8e6bcf74592ed09d4714678c764bd7fe0d",
          "f160a08b5bfc5fa3", 0x8000000000001010, 32),
      Eq("d5b644e72fcb325bc31865e1dc1474ec2a1c71a5ea14472b5d6f5e54b28bbabb"));
}

TEST_P(ChaChaImplBackendTest, ChaCha20MatchesReferenceAtRandomOffsets) {
  const Implementation& implementation = GetParam();
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "135cb36f613c2d6e8c83ca4cbb58c8ca49da01f2a5f361c8b6c759acf1b165e4",
          "10f835ffaf4d2ad4", 0x0, 32),
      Eq("f79a3a3077a6254b7fb70454ede22d377f9149c0d47f0435d41596217846ea65"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "2ae69f6939f49c2da168e43c498dee4f484c6fb3fe1bd008e750f3ce63b1f58e",
          "3f41b858c8095fa1", 0x3c, 32),
      Eq("c72593440c881ee76beffbefaa4445887c4ad7acab9f5fb1d7d88d06bd2d1d03"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "b822152b4b5fe3a673b7f1d3d3a7a00493d66f0ad9b7ecf2ee135980f121546c",
          "c67752372325ce3e", 0x1c0, 32),
      Eq("0d3a6ea498d2b28d27bdb1f45c180e6c15493e65feb7d484429fbcca5ca7ca3d"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "892f7d803a8fb545658af12e490651f09ce0529cd5e8846af489810601e17ab4",
          "4d4b6bd6ff13ad7e", 0x1f4, 32),
      Eq("4e34aa67ad0e92e59c5c4b1c889b356c424a328d895af89dee65c80e3936f9c8"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "8218eab8efa1a82fe23a53a91efb64cd5fcd633bb09ca069016fe1afb3325f65",
          "09e24e1f593f7415", 0x200, 32),
      Eq("a7909f87da6bc3dc846e1b49d6294a372f972ffe4217a2f42de15adba94b8cbe"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "a16f348c71beedc07698795100851ba6a6f950bf3c67f6e398a7577d8ea6641f",
          "ebb4ae483d233aaf", 0x3fd, 32),
      Eq("7cf0011594be9c716419f1dcf8abcf8b8c4e27d8fa8103353dd5af9f5fa3568c"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "35a55f987f957f19cd3aceab6d069e2e3dd3dd0703cb302d3232dc45d67f97f1",
          "7737d2d987a40c4e", 0x3fffffff03, 32),
      Eq("fbceee875d2ef7c1a64497d82685cb369ef25f5838fed2611a2d7a97f613046d"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "17db84a14a43407e4d387c21d33733687dbbc43bd77bb995a62e84932d805152",
          "0293c2a5563e75a7", 0x3ffffffff8, 32),
      Eq("c8bd41584b352ae3443c53fe4f5794cd5329cab85010ddddf528855267c6cdfe"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "b0d51f61d83ad4a89b83cad6c0d8ca47da06728bebb1d88766c4da9dcf4c78f8",
          "e0f6e8a2f293f227", 0x123456789abcde8, 32),
      Eq("5f3dedb8a1fe199f5cc94450aee1f97fccc486310a22895517ad9b7ac1235521"));
  EXPECT_THAT(
      BytesAt(
          implementation, 20,
          "8f3ddf82a5a185256393b3f429882dfcbc2f282c913da110c578eed2696256f9",
          "95046d25a0b602f5", 0x8000000000001010, 32),
      Eq("505085441f2f7970006def2df13774293f742fead4387152193e9d9abc76d15c"));
}

INSTANTIATE_TEST_SUITE_P(
    Supported, ChaChaImplBackendTest, ValuesIn(SupportedImplementations()),
    [](const testing::TestParamInfo<Implementation>& param_info) {
      std::string name;
      for (const char c : absl::string_view(param_info.param.name)) {
        if (std::isalnum(static_cast<unsigned char>(c))) name += c;
      }
      return name;
    });

}  // namespace
}  // namespace chacha_internal
}  // namespace random_internal
ABSL_NAMESPACE_END
}  // namespace absl
