// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/object-stats.h"

#include <iterator>
#include <string_view>
#include <unordered_set>

#include "src/objects/fixed-array-inl.h"
#include "src/objects/objects-inl.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {
namespace heap {

TEST(ObjectStats, NoClashWithInstanceTypes) {
  static constexpr std::string_view kVirtualTypes[] = {
#define ADD_VIRTUAL_INSTANCE_TYPE(type) #type,
      VIRTUAL_INSTANCE_TYPE_LIST(ADD_VIRTUAL_INSTANCE_TYPE)
#undef ADD_VIRTUAL_INSTANCE_TYPE
  };
  static constexpr std::string_view kRegularTypes[] = {
#define ADD_REGULAR_INSTANCE_TYPE(type) #type,
      INSTANCE_TYPE_LIST(ADD_REGULAR_INSTANCE_TYPE)
#undef ADD_REGULAR_INSTANCE_TYPE
  };

  std::unordered_set<std::string_view> virtual_types(std::begin(kVirtualTypes),
                                                     std::end(kVirtualTypes));
  for (std::string_view type : kRegularTypes) {
    EXPECT_FALSE(virtual_types.contains(type)) << type;
  }
}

}  // namespace heap
}  // namespace internal
}  // namespace v8
