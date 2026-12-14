// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "debug-helper.h"
#include "src/handles/handles.h"

namespace d = v8::debug_helper;
namespace i = v8::internal;

extern "C" {
V8_DEBUG_HELPER_EXPORT d::HandleValueResult _v8_debug_helper_GetHandleValue(
    d::HandleStorageKind storage_kind, uintptr_t storage_value,
    d::MemoryAccessor memory_accessor, uintptr_t storage_address) {
  switch (storage_kind) {
    case d::HandleStorageKind::kDirect:
      if (storage_value == i::kTaggedNullAddress) {
        return {d::MemoryAccessResult::kOk, true, 0, 0};
      }
      return {d::MemoryAccessResult::kOk, false, storage_value,
              storage_address};
    case d::HandleStorageKind::kIndirect: {
      if (storage_value == 0) {
        return {d::MemoryAccessResult::kOk, true, 0, 0};
      }
      i::Address value = 0;
      d::MemoryAccessResult status =
          memory_accessor(storage_value, &value, sizeof(value));
      if (status != d::MemoryAccessResult::kOk) {
        return {status, false, 0, 0};
      }
      return {status, false, value, storage_value};
    }
  }
  UNREACHABLE();
}
}
