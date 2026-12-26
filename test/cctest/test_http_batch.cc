#include "node_http_batch.h"

#include <cstdint>
#include <unordered_map>

#include "gtest/gtest.h"

using node::http_batch::NextFreeId;

TEST(HttpBatch, NextFreeIdCountsUp) {
  std::unordered_map<uint32_t, int> used;
  EXPECT_EQ(NextFreeId(0, used), 1u);
  EXPECT_EQ(NextFreeId(41, used), 42u);
}

TEST(HttpBatch, NextFreeIdSkipsUsedIds) {
  std::unordered_map<uint32_t, int> used = {{2, 0}, {3, 0}, {5, 0}};
  EXPECT_EQ(NextFreeId(1, used), 4u);
  EXPECT_EQ(NextFreeId(4, used), 6u);
}

TEST(HttpBatch, NextFreeIdWrapsAround) {
  std::unordered_map<uint32_t, int> used;
  EXPECT_EQ(NextFreeId(UINT32_MAX - 1, used), UINT32_MAX);
  // Zero is not an id.
  EXPECT_EQ(NextFreeId(UINT32_MAX, used), 1u);
  // Ids still in use after the counter wrapped around are skipped.
  used = {{UINT32_MAX, 0}, {1, 0}, {2, 0}};
  EXPECT_EQ(NextFreeId(UINT32_MAX - 1, used), 3u);
}
