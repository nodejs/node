// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --stress-incremental-marking

// Test builtins that copy elements into a new backing store, with lengths
// around the limit up to which the copy is done inline. While marking, the
// elements are instead copied one by one.

const kLengths = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 18, 31, 32, 33];

const kMakeElement = {
  smi: i => i + 10,
  object: i => 's' + i,
  double: i => i + 0.5,
};

function makeArray(length, makeElement) {
  const a = [];
  for (let i = 0; i < length; i++) a.push(makeElement(i));
  return a;
}

for (const makeElement of Object.values(kMakeElement)) {
  for (const length of kLengths) {
    const a = makeArray(length, makeElement);
    const expected = [];
    for (let i = 0; i < length; i++) expected.push(makeElement(i));

    assertEquals(expected, a.slice());
    assertEquals(expected, [...a]);
    assertEquals(expected.slice(1), a.slice(1));
    assertEquals(expected, a.toSorted(() => 0));
    for (let start = 0; start < length; start++) {
      const spliced = a.toSpliced(start, 1);
      assertEquals(length - 1, spliced.length);
      for (let i = 0; i < length - 1; i++) {
        assertEquals(makeElement(i < start ? i : i + 1), spliced[i]);
      }
    }
    assertEquals(expected, a);
  }
}
