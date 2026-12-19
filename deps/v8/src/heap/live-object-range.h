// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_LIVE_OBJECT_RANGE_H_
#define V8_HEAP_LIVE_OBJECT_RANGE_H_

#include <utility>

#include "src/common/globals.h"
#include "src/heap/marking.h"
#include "src/objects/heap-object.h"

namespace v8::internal {

class NormalPage;

// Iterates over marked objects on a `NormalPage`. Callers must ensure no filler
// objects have their markbit set on `page` (for example, Scavenger temporarily
// reuses `MarkingBitmap` as an object-start bitmap that can include fillers).
template <ConcurrencyMode kConcurrencyMode>
class LiveObjectRange final {
 public:
  class iterator final {
   public:
    using value_type = std::pair<Tagged<HeapObject>, SafeHeapObjectSize>;
    using pointer = const value_type*;
    using reference = const value_type&;
    using iterator_category = std::forward_iterator_tag;

    iterator() = default;
    explicit inline iterator(const NormalPage* page);

    inline iterator& operator++();
    inline iterator operator++(int);

    bool operator==(iterator other) const {
      return current_object_ == other.current_object_;
    }
    bool operator!=(iterator other) const { return !(*this == other); }

    value_type operator*() {
      return std::make_pair(current_object_, SafeHeapObjectSize(current_size_));
    }

   private:
    inline void Advance();
    static inline std::pair<Tagged<Map>, SafeHeapObjectSize> ReadMapAndSize(
        Tagged<HeapObject> object);

    const NormalPage* const page_ = nullptr;
    const MarkBit::CellType* const cells_ = nullptr;
    MarkingBitmap::CellIndex current_cell_index_ = 0;
    MarkingBitmap::CellType current_cell_ = 0;
    Tagged<HeapObject> current_object_;
    uint32_t current_size_ = 0;
  };

  explicit LiveObjectRange(const NormalPage* page) : page_(page) {}

  inline iterator begin();
  inline iterator end();

 private:
  const NormalPage* const page_;
};

}  // namespace v8::internal

#endif  // V8_HEAP_LIVE_OBJECT_RANGE_H_
