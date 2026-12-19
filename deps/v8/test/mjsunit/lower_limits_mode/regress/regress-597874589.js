// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --flag-processing-mode=ignore-contradictions --no-verify-heap --no-enable-slow-asserts

// Runtime_ObjectAssignTryFastcase must propagate exceptions thrown by
// JSReceiver::SetOrCopyDataProperties when growing fast elements exceeds
// FixedArray::kMaxLength, instead of hitting DCHECK(res.FromJust()) in debug
// builds or leaking a pending exception in release builds.

const kMax = d8.constants.maxFixedArrayCapacity;

function newElementsCapacity(oldCapacity) {
  const newCap = oldCapacity + (oldCapacity >> 1) + 16;
  if (newCap > kMax && oldCapacity + 16 <= kMax) {
    return kMax;
  }
  return newCap;
}

// Compute stepping indices so that inserting them in ascending order grows the
// fast elements backing store to a capacity in (kMax - 1040, kMax - 17]
// (staying within JSObject::kMaxGap = 1024 at every step, and starting at a
// capacity <= JSObject::kMaxUncheckedOldFastElementsLength = 500 so it stays
// fast even if target is promoted to old space) without clamping to kMax
// prematurely.
const growthIndices = [];
let targetCap = kMax - 17;
while (targetCap >= 17) {
  let x = Math.floor(((targetCap - 16) * 2) / 3);
  while (newElementsCapacity(x + 1) <= targetCap) x++;
  while (x > 0 && newElementsCapacity(x) > targetCap) x--;
  const idx = x - 1;
  if (idx < 0) break;
  growthIndices.push(idx);
  if (newElementsCapacity(idx + 1) <= 500) break;
  targetCap = idx;
}
growthIndices.reverse();

const source = {};
source.a = 1;

// Populate enough elements so ShouldConvertToSlowElements stays false when
// growing up to and past kMax, filling within each step's allocated capacity
// so the stepping sequence replays identically on the fresh target object in
// Object.assign({}, source).
const used = Math.floor(kMax / 12) + 2;
let count = 0;
for (const idx of growthIndices) {
  source[idx] = 1;
  count++;
  const cap = newElementsCapacity(idx + 1);
  for (let i = idx + 1; i < cap && count < used; i++) {
    source[i] = 1;
    count++;
  }
}

// Grow source's backing store to exactly kMax via kMax - 17, store at
// kMax - 16 without resizing, then delete kMax - 17. When Object.assign copies
// keys in ascending order into a fresh {}, target reaches capacity <= kMax - 17
// right before kMax - 16, so adding kMax - 16 computes
// NewElementsCapacity(kMax - 15) > kMax and throws RangeError.
source[kMax - 17] = 1;
source[kMax - 16] = 1;
delete source[kMax - 17];

assertThrows(
    () => Object.assign({}, source), RangeError, /Invalid array length/);

// Verify no pending exception was leaked after the failed Object.assign.
assertEquals({a: 1}, Object.assign({}, {a: 1}));
