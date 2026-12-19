// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "testing/gtest/include/gtest/gtest.h"
#include "tools/v8windbg/test/v8windbg-test.h"

namespace v8 {
namespace internal {

TEST(V8windbgTest, V8windbg) { v8windbg_test::RunTests(); }

TEST(V8windbgTest, V8windbgHandles) { v8windbg_test::RunHandleTests(); }

#if defined(_M_X64)
TEST(V8windbgTest, V8windbgHandlesOptimized) {
  v8windbg_test::RunHandleTests(true);
}
#endif

}  // namespace internal
}  // namespace v8
