// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// JSReceiver::SetOrCopyDataProperties must propagate RangeErrors thrown by
// CreateDataProperty when hitting FixedArray / dictionary capacity limits,
// instead of crashing in Maybe::FromJust().

const kMax = d8.constants.maxFixedArrayCapacity;

// 1. Fast elements overflow past FixedArray::kMaxLength during object spread
// (SetOrCopyDataProperties slow path).
{
  const kIndex = kMax - 16;
  const kCap = kIndex - 1023;
  // Choose duplicate and used counts so ShouldConvertToSlowElements stays
  // false both during JSON.parse and when adding kIndex (which is < kMaxGap
  // past kCap and causes NewElementsCapacity(kIndex + 1) > kMax).
  const kJsonDuplicateCount = Math.floor(kMax / 24) + 1;
  const kUsedElements = Math.floor(kMax / 12) + 2;

  const json =
      '{' + '"0":true,'.repeat(kJsonDuplicateCount) + '"' + (kCap - 1) +
      '":true}';
  const o = JSON.parse(json);
  for (let i = 0; i < kUsedElements; i++) {
    o[i] = 1;
  }
  const b = {};
  b[kIndex] = 1;

  assertThrows(() => ({...o, ...b}), RangeError, /Invalid array length/);
}

// 2 & 3. Dictionary capacity overflows (only run in lower_limits_mode where
// dictionary limits are small and fast to reach). Each operand stays below the
// OrderedHashSet limit in KeyAccumulator::GetKeys, while their disjoint union
// exceeds the NumberDictionary / NameDictionary capacity limit (174,762).
if (kMax <= 1024 * 1024) {
  // 2. NumberDictionary elements overflow in SetOrCopyDataProperties.
  {
    const a = {};
    const b = {};
    // Stride > kMaxGap (1024) keeps elements in dictionary mode.
    for (let i = 0; i < 100000; i++) {
      a[i * 2000] = 1;
      b[i * 2000 + 1] = 1;
    }
    assertThrows(() => ({...a, ...b}), RangeError, /Invalid array length/);
  }

  // 3. NameDictionary properties overflow in SetOrCopyDataProperties.
  {
    const a = {};
    const b = {};
    for (let i = 0; i < 100000; i++) {
      a['a' + i] = i;
      b['b' + i] = i;
    }
    assertThrows(
        () => ({...a, ...b}), RangeError, /Too many properties to enumerate/);
  }
}
