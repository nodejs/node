// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/objects/property-details.h"

#include <limits>

#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

// This test will trigger a CHECK failure.
TEST(PropertyDetailsTest, ExceedMaxEnumerationIndex) {
  int too_large_enum_index = std::numeric_limits<int>::max();

  // Death tests will retry when run inside a loop, causing quadratic behaviour,
  // so just test set_index for a single PropertyDetails instead of all of
  // make_details().
  PropertyDetails details(PropertyKind::kData, NONE, PropertyCellType::kNoCell);
  EXPECT_DEATH_IF_SUPPORTED(details = details.set_index(too_large_enum_index),
                            "");
}

}  // namespace internal
}  // namespace v8
