// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <Windows.h>

#include "src/handles/handles.h"

namespace v8::internal::v8windbg_test {

extern "C" V8_NOINLINE Address V8WindbgRegisterAnchor(Handle<Object> live,
                                                      Address* volatile* slot) {
  // The volatile load must execute, but the unused handle need not survive the
  // call. The used parameter must survive it, typically in a nonvolatile
  // register.
  [[maybe_unused]] Handle<Object> unavailable(*slot);
  SetLastError(0);
  __debugbreak();
  return live.address();
}

}  // namespace v8::internal::v8windbg_test
