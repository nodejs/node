// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_TRUSTED_RANGE_H_
#define V8_HEAP_TRUSTED_RANGE_H_

#include <algorithm>

#include "include/v8-internal.h"
#include "src/common/globals.h"
#include "src/utils/allocation.h"

namespace v8 {
namespace internal {

#ifdef V8_ENABLE_SANDBOX

// When the sandbox is enabled, the heap's trusted spaces are located outside
// of the sandbox so that an attacker cannot corrupt their contents. This
// special virtual memory cage hosts them. It also acts as a pointer
// compression cage inside of which compressed pointers can be used to
// reference objects. We have one trusted range per isolate group.
class V8_EXPORT_PRIVATE TrustedRange final : public VirtualMemoryCage {
 public:
  static constexpr size_t kGuardRegionSize =
#if CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
      std::max<size_t>(1 * MB, kContiguousReadOnlyReservationSize);
#else
      1 * MB;
#endif  // CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL

  ~TrustedRange() override;

  bool InitReservation(size_t requested);
  void Free();
};

#endif  // V8_ENABLE_SANDBOX

}  // namespace internal
}  // namespace v8

#endif  // V8_HEAP_TRUSTED_RANGE_H_
