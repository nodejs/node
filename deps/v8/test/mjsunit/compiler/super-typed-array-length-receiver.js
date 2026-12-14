// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

const lookupStart = new Uint8Array(10);
const receiver = new Uint8Array(3);
const home = {
  __proto__: lookupStart,
  getLength() { return super.length; },
};
const getLength = home.getLength;

%PrepareFunctionForOptimization(getLength);
assertEquals(3, getLength.call(receiver));
assertEquals(3, getLength.call(receiver));
%OptimizeFunctionOnNextCall(getLength);
assertEquals(3, getLength.call(receiver));
assertOptimized(getLength);

assertEquals(4, getLength.call(new Uint16Array(4)));
assertThrows(() => getLength.call({}), TypeError);
assertEquals(3, getLength.call(receiver));
assertOptimized(getLength);
