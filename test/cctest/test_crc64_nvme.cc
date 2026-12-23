#include "crc64_nvme.h"

#include <cstddef>
#include <cstdint>
#include <vector>

#include "gtest/gtest.h"

namespace {

using node::crc64nvme::Extend;
using node::crc64nvme::ExtendPortable;

// A bit-by-bit implementation to compare against.
uint64_t Reference(uint64_t crc, const uint8_t* data, size_t size) {
  crc = ~crc;
  for (size_t i = 0; i < size; i++) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ ((crc & 1) ? 0x9a6c9329ac4bc9b5 : 0);
    }
  }
  return ~crc;
}

std::vector<uint8_t> MakeData(size_t size) {
  std::vector<uint8_t> data(size);
  uint32_t seed = 12345;
  for (size_t i = 0; i < size; i++) {
    seed = seed * 1103515245 + 12345;
    data[i] = static_cast<uint8_t>(seed >> 16);
  }
  return data;
}

}  // anonymous namespace

TEST(Crc64NvmeTest, CheckValue) {
  const uint8_t* data = reinterpret_cast<const uint8_t*>("123456789");
  EXPECT_EQ(Reference(0, data, 9), 0xae8b14860a799888);
  EXPECT_EQ(ExtendPortable(0, data, 9), 0xae8b14860a799888);
  EXPECT_EQ(Extend(0, data, 9), 0xae8b14860a799888);
}

TEST(Crc64NvmeTest, Empty) {
  EXPECT_EQ(ExtendPortable(0, nullptr, 0), 0u);
  EXPECT_EQ(Extend(0, nullptr, 0), 0u);
  EXPECT_EQ(ExtendPortable(0x123456789abcdef0, nullptr, 0), 0x123456789abcdef0);
  EXPECT_EQ(Extend(0x123456789abcdef0, nullptr, 0), 0x123456789abcdef0);
}

// The portable implementation is not what Extend() runs on most machines, so
// both are compared with the reference for every length that reaches a
// different code path, at different alignments.
TEST(Crc64NvmeTest, MatchesReference) {
  const std::vector<uint8_t> data = MakeData(8192);
  for (size_t size = 0; size <= 1024; size++) {
    for (size_t offset = 0; offset < 3; offset++) {
      const uint8_t* ptr = data.data() + offset;
      uint64_t crc = size % 2 == 0 ? 0 : size * 0x9e3779b97f4a7c15;
      uint64_t expected = Reference(crc, ptr, size);
      EXPECT_EQ(ExtendPortable(crc, ptr, size), expected)
          << "size=" << size << " offset=" << offset;
      EXPECT_EQ(Extend(crc, ptr, size), expected)
          << "size=" << size << " offset=" << offset;
    }
  }
  uint64_t expected = Reference(0, data.data(), data.size());
  EXPECT_EQ(ExtendPortable(0, data.data(), data.size()), expected);
  EXPECT_EQ(Extend(0, data.data(), data.size()), expected);
}

TEST(Crc64NvmeTest, Chaining) {
  const std::vector<uint8_t> data = MakeData(4099);
  uint64_t expected = Reference(0, data.data(), data.size());
  for (size_t split : {size_t{0},
                       size_t{1},
                       size_t{15},
                       size_t{16},
                       size_t{255},
                       size_t{2048},
                       size_t{4098},
                       data.size()}) {
    const uint8_t* rest = data.data() + split;
    size_t rest_size = data.size() - split;
    EXPECT_EQ(Extend(Extend(0, data.data(), split), rest, rest_size), expected)
        << "split=" << split;
    EXPECT_EQ(
        ExtendPortable(ExtendPortable(0, data.data(), split), rest, rest_size),
        expected)
        << "split=" << split;
  }
}
