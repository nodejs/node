// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --flag-processing-mode=ignore-contradictions --no-enable-slow-asserts

// CanCloneObjectForObjectAssign must propagate exceptions thrown by
// KeyAccumulator::GetKeys when the source object has more enumerable keys than
// OrderedHashSet::MaxCapacity(), instead of crashing on
// CHECK(res.ToHandle(&keys)).

const kMaxFixedArrayCapacity = d8.constants.maxFixedArrayCapacity;
const kMaxOrderedHashSetCapacity = Math.floor((kMaxFixedArrayCapacity - 3) / 5);

let kMaxPow2Capacity = 1;
while (kMaxPow2Capacity * 2 <= kMaxOrderedHashSetCapacity) {
  kMaxPow2Capacity *= 2;
}

const o = {};
o.a = 1;
for (let i = 0; i < kMaxPow2Capacity; i++) {
  o[i] = 0;
}

assertThrows(() => Object.assign({}, o), RangeError);

// Verify no pending exception was leaked after the failed Object.assign.
assertEquals({a: 1}, Object.assign({}, {a: 1}));
