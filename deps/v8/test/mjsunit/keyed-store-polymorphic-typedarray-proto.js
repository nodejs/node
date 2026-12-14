// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

let nextStoreId = 0;

function makeStore() {
  // Unique source per call avoids reusing cached feedback across subtests.
  return new Function('a', 'i', 'v', `/* ${nextStoreId++} */ a[i] = v;`);
}

function testPolymorphicStore(
    makeElements, makeDoubleElements, makeSmiElements, index, typedArray) {
  const intermediate = {};

  function makeReceiver() {
    const array = makeElements();
    Object.setPrototypeOf(array, intermediate);
    return array;
  }

  const store = makeStore();
  %EnsureFeedbackVectorForFunction(store);

  // Record receiver's map as monomorphic with a fast element store handler.
  const initial = makeReceiver();
  store(initial, index, 20);
  assertEquals(20, initial[index]);

  // Reparent through a frozen object and force a polymorphic update so the
  // existing entry downgrades to the slow Smi handler, dropping its prototype
  // validity cell.
  Object.setPrototypeOf(intermediate, Object.freeze({}));
  const doubleArray = makeDoubleElements();
  doubleArray.extra = 1;
  store(doubleArray, index, 2.5);

  // Reparent to the TypedArray and force another polymorphic update so
  // StoreElementPolymorphicHandlers re-evaluates receiver's map without a
  // prior validity cell; it must stay slow instead of installing a fresh cell.
  Object.setPrototypeOf(intermediate, typedArray);
  const smiArray = makeSmiElements();
  smiArray.other = 2;
  store(smiArray, index, 2);

  // Index is out of bounds for typedArray, so TypedArray.[[Set]] on the
  // prototype must swallow the store without mutating target.
  const target = makeReceiver();
  store(target, index, 99);
  assertFalse(index in target);
  assertEquals(undefined, target[index]);
  return target;
}

function testGrowingStore(typedArray) {
  const target = testPolymorphicStore(
      () => [10], () => [1.5], () => [1], 1, typedArray);
  assertEquals(1, target.length);
}

function testHoleyStore(typedArray) {
  testPolymorphicStore(() => [, 10], () => [, 1.5], () => [, 1], 0, typedArray);
}

// Fixed-length TypedArray prototype.
testGrowingStore(new Int32Array(1));
testHoleyStore(new Int32Array(0));

// Resizable ArrayBuffer (RAB)-backed TypedArray prototype.
testGrowingStore(new Int32Array(new ArrayBuffer(4, {maxByteLength: 16})));
testHoleyStore(new Int32Array(new ArrayBuffer(0, {maxByteLength: 16})));

// Growable SharedArrayBuffer (GSAB)-backed TypedArray prototype.
testGrowingStore(new Int32Array(new SharedArrayBuffer(4, {maxByteLength: 16})));
testHoleyStore(new Int32Array(new SharedArrayBuffer(0, {maxByteLength: 16})));
