// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

function makeSingleElementArray() {
  const arr = [];
  Object.defineProperty(arr, 0, {
    enumerable: true,
    configurable: true,
    get() {
      arr.length = 0;
      arr[0] = 0.5;
      return 123;
    },
  });
  return arr;
}

assertEquals([['0', 123]], Object.entries(makeSingleElementArray()));
assertEquals([123], Object.values(makeSingleElementArray()));

function makeMultiElementArray() {
  const arr = [, 2, 3];
  Object.defineProperty(arr, 0, {
    enumerable: true,
    configurable: true,
    get() {
      arr.length = 0;
      arr[0] = 0.5;
      arr[1] = 1.5;
      return 123;
    },
  });
  return arr;
}

assertEquals([['0', 123], ['1', 1.5]], Object.entries(makeMultiElementArray()));
assertEquals([123, 1.5], Object.values(makeMultiElementArray()));
