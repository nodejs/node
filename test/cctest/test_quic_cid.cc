#include "quic/guard.h"
#ifndef OPENSSL_NO_QUIC
#include <env-inl.h>
#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>
#include <node_hash.h>
#include <quic/cid.h>
#include <quic/tokens.h>
#include <util-inl.h>
#include <cstring>
#include <string>
#include <unordered_set>

using node::SipHash13;
using node::SipHashKey;
using node::quic::CID;
using node::quic::StatelessResetToken;

TEST(CID, Basic) {
  auto& random = CID::Factory::random();
  {
    // Check that the kInvalid CID is indeed invalid.
    CHECK(!CID::kInvalid);
  }
  {
    const auto cid = random.Generate();
    CHECK_EQ(cid.length(), CID::kMaxLength);
    CHECK(cid);
    CHECK_EQ(cid, cid);
  }
  {
    const auto cid = random.Generate(5);
    CHECK_EQ(cid.length(), 5);
    CHECK(cid);
  }
  {
    const auto cid1 = random.Generate();
    const auto cid2 = random.Generate();
    CHECK_NE(cid1, cid2);
  }
  {
    const auto cid1 = random.Generate(5);
    const auto cid2 = random.Generate();
    CHECK_NE(cid1, cid2);
  }
  {
    const auto cid1 = random.Generate();
    const auto cid2 = random.Generate(5);
    CHECK_NE(cid1, cid2);
  }
  {
    // They are copy constructible...
    CID cid = CID::kInvalid;
    CHECK(!cid);
    CHECK_EQ(cid.length(), 0);
    CHECK_EQ(CID::kInvalid, cid);

    const auto cid2 = random.Generate();
    const auto cid3 = cid2;
    CHECK_EQ(cid2, cid3);
  }
  {
    const auto cid1 = random.Generate();
    const auto cid2 = random.Generate();
    const auto cid3 = random.Generate();

    CID::Map<std::string> map;
    map[cid1] = "hello";
    map[cid2] = "there";
    CHECK_EQ(map[cid1], "hello");
    CHECK_EQ(map[cid2], "there");
    CHECK_NE(map[cid2], "hello");
    CHECK_NE(map[cid1], "there");

    // Remove the two CIDs.
    CHECK_EQ(map.erase(cid1), 1);
    CHECK_EQ(map.erase(cid2), 1);

    // Make sure they were removed.
    CHECK_EQ(map.find(cid1), map.end());
    CHECK_EQ(map.find(cid2), map.end());

    // The cid3 is not in the map, so it should not be found.
    CHECK_EQ(map.find(cid3), map.end());
  }
  {
    ngtcp2_cid cid_;
    uint8_t data[] = {1, 2, 3, 4, 5};
    ngtcp2_cid_init(&cid_, data, 5);
    const CID cid(cid_);
    // This variation of the constructor copies the cid_, so if we
    // modify the original data it doesn't change in the CID.
    cid_.data[0] = 9;
    CHECK_EQ(cid.length(), 5);
    CHECK_EQ(cid.ToString(), "0102030405");
  }
  {
    ngtcp2_cid cid_;
    uint8_t data[] = {1, 2, 3, 4, 5};
    ngtcp2_cid_init(&cid_, data, 5);
    const CID cid(&cid_);
    // This variation of the constructor wraps the cid_, so if we
    // modify the original data it does change in the CID... not
    // that this is something we would normally do.
    cid_.data[0] = 9;
    CHECK_EQ(cid.length(), 5);
    CHECK_EQ(cid.ToString(), "0902030405");
  }
  {
    // Generate a bunch to ensure that the pool is regenerated.
    for (int n = 0; n < 5000; n++) {
      CHECK(random.Generate());
    }
  }
  {
    ngtcp2_cid cid_;
    // Generate a bunch to ensure that the pool is regenerated.
    for (int n = 0; n < 5000; n++) {
      CHECK(random.GenerateInto(&cid_, 10));
      CHECK_EQ(cid_.datalen, 10);
    }
  }
}

TEST(CID, SipHash13Vectors) {
  // Reference values from CPython's siphash13 (the str hash for ASCII
  // input) with PYTHONHASHSEED=0 (zero key) and PYTHONHASHSEED=1. The
  // message is "ABCD..." truncated to the given length.
  struct Vector {
    size_t len;
    uint64_t zero_key;
    uint64_t seed1_key;
  };
  static constexpr Vector kVectors[] = {
      {1, 0xebd11618f299a286ULL, 0x29c84be8a97f7743ULL},
      {7, 0xa403a794d701b440ULL, 0x6fa97874ebfa21f8ULL},
      {8, 0xb9b64644c5c3ddaeULL, 0x81e25949527a47ffULL},
      {9, 0xefcfa4bce88abc11ULL, 0x211fae1c7844a4faULL},
      {15, 0x6dbd165c1d041cafULL, 0xd6f44c476ef1af34ULL},
      {16, 0xf3515b9070fa6f24ULL, 0x82a6e873b940c5ccULL},
      {17, 0xb738ac62bf8cab50ULL, 0x8187bcefa198faedULL},
      {20, 0xb84ba6d7321c6ff4ULL, 0x1ec392a7750557c9ULL},
  };
  const SipHashKey zero_key{0, 0};
  const SipHashKey seed1_key{0xaed66ce184be2329ULL, 0xebe9bbf1f1499052ULL};
  uint8_t msg[20];
  for (size_t i = 0; i < sizeof(msg); i++) msg[i] = 'A' + i;
  for (const auto& v : kVectors) {
    EXPECT_EQ(SipHash13(zero_key, msg, v.len), v.zero_key) << v.len;
    EXPECT_EQ(SipHash13(seed1_key, msg, v.len), v.seed1_key) << v.len;
  }
}

// The unkeyed HashBytes() used to hash CIDs and stateless reset tokens
// has public constants: if the 64 bits that are XORed with kSecret[1]
// before the final multiply equal kSecret[1], the multiply yields zero
// and the hash depends only on the length. A peer could use that to
// plant any number of entries in a single bucket. Check that inputs
// built that way do not collide under the keyed hash.
TEST(CID, CraftedInputsDoNotCollide) {
  static constexpr size_t kCount = 1000;
  {
    static constexpr size_t kLen = CID::kMaxLength;
    std::unordered_set<size_t> hashes;
    for (size_t i = 0; i < kCount; i++) {
      uint8_t buf[kLen] = {};
      uint64_t a = node::hash_detail::kSecret[1] ^ kLen;
      memcpy(buf + kLen - 16, &a, sizeof(a));
      memcpy(buf + kLen - 8, &i, sizeof(i));
      hashes.insert(CID::Hash()(CID(buf, kLen)));
    }
    EXPECT_GT(hashes.size(), kCount - 2);
  }
  {
    static constexpr size_t kLen = StatelessResetToken::kStatelessTokenLen;
    std::unordered_set<size_t> hashes;
    for (size_t i = 0; i < kCount; i++) {
      uint8_t buf[kLen] = {};
      uint64_t a = node::hash_detail::kSecret[1];
      memcpy(buf, &a, sizeof(a));
      memcpy(buf + 8, &i, sizeof(i));
      hashes.insert(StatelessResetToken::Hash()(StatelessResetToken(buf)));
    }
    EXPECT_GT(hashes.size(), kCount - 2);
  }
}
#endif  // OPENSSL_NO_QUIC
