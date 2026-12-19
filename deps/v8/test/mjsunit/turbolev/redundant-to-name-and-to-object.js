// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

const symbol = Symbol();
const fields = {name: 11, [symbol]: 22};
const other = {other: 33};

// Expose the input type only after graph building.
function identity(value) { return value; }
%PrepareFunctionForOptimization(identity);
%DisableEagerInlining(identity);

function read(key) {
  // Destructuring emits ToName for the computed key excluded from rest.
  const {[identity(key)]: value, ...rest} = fields;
  return [value, Object.hasOwn(rest, symbol)];
}

function firstKey(object) {
  // for-in emits ToObject before enumerating the keys.
  for (const key in identity(object)) return key;
}

function readKnownName(useSymbol) {
  return read(useSymbol ? symbol : 'name');
}

function firstKeyOfKnownObject(useOther) {
  return firstKey(useOther ? other : fields);
}

function check(f, a, expectedA, b, expectedB) {
  %PrepareFunctionForOptimization(f);
  assertEquals(expectedA, f(a));
  assertEquals(expectedB, f(b));
  %OptimizeFunctionOnNextCall(f);
  assertEquals(expectedA, f(a));
  assertEquals(expectedB, f(b));
  assertOptimized(f);
}

%PrepareFunctionForOptimization(read);
%PrepareFunctionForOptimization(firstKey);
check(readKnownName, false, [11, true], true, [22, false]);
check(firstKeyOfKnownObject, false, 'name', true, 'other');

let conversions = 0;
const key = {
  [Symbol.toPrimitive]() {
    ++conversions;
    return symbol;
  }
};

check(read, 'name', [11, true], key, [22, false]);
assertEquals(2, conversions);
check(firstKey, fields, 'name', 'ab', '0');
