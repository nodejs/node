// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_TOOLS_V8WINDBG_TEST_V8WINDBG_TEST_H_
#define V8_TOOLS_V8WINDBG_TEST_V8WINDBG_TEST_H_

namespace v8 {
namespace internal {
namespace v8windbg_test {

void RunTests();
void RunHandleTests(bool optimized = false);
}
}  // namespace internal
}  // namespace v8

#endif  // V8_TOOLS_V8WINDBG_TEST_V8WINDBG_TEST_H_
