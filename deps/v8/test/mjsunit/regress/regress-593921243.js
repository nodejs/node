// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function makeDetachedProxy() {
  const r = Realm.create();
  const proxy = Realm.global(r);
  Realm.detachGlobal(r);
  return proxy;
}

function testHoleyStore(optimize) {
  const proxy = makeDetachedProxy();
  const mid = {};

  function store(a, doStore) {
    if (doStore) {
      a[0] = 42;
    }
  }

  function makeReceiver() {
    const a = [, 1];
    Object.setPrototypeOf(a, mid);
    return a;
  }

  // Warm the keyed store with monomorphic feedback while the prototype chain
  // is plain: array -> mid -> Object.prototype.
  %PrepareFunctionForOptimization(store);
  for (let i = 0; i < 5; i++) {
    const a = makeReceiver();
    store(a, true);
    assertEquals(42, a[0]);
  }

  // Attach the detached global proxy onto the prototype chain.
  Object.setPrototypeOf(mid, proxy);

  // Reference unoptimized behavior: must throw TypeError and leave the slot
  // absent.
  {
    const a = makeReceiver();
    assertThrows(() => { a[0] = 42; }, TypeError);
    assertFalse(Object.hasOwn(a, 0));
  }

  // Optimize without executing the throwing store so monomorphic feedback is
  // preserved.
  optimize(store);
  store(makeReceiver(), false);

  // Executing the optimized store must still perform the prototype access
  // check and throw TypeError without modifying the array.
  {
    const a = makeReceiver();
    assertThrows(() => store(a, true), TypeError);
    assertFalse(Object.hasOwn(a, 0));
  }
}

function testGrowingStore(optimize) {
  const proxy = makeDetachedProxy();
  const mid = {};

  function store(a, doStore) {
    if (doStore) {
      a[1] = 42;
    }
  }

  function makeReceiver() {
    const a = [1];
    Object.setPrototypeOf(a, mid);
    return a;
  }

  %PrepareFunctionForOptimization(store);
  for (let i = 0; i < 5; i++) {
    const a = makeReceiver();
    store(a, true);
    assertEquals(42, a[1]);
  }

  Object.setPrototypeOf(mid, proxy);

  {
    const a = makeReceiver();
    assertThrows(() => { a[1] = 42; }, TypeError);
    assertFalse(Object.hasOwn(a, 1));
  }

  optimize(store);
  store(makeReceiver(), false);

  {
    const a = makeReceiver();
    assertThrows(() => store(a, true), TypeError);
    assertFalse(Object.hasOwn(a, 1));
  }
}

testHoleyStore(fn => %OptimizeMaglevOnNextCall(fn));
testHoleyStore(fn => %OptimizeFunctionOnNextCall(fn));
testGrowingStore(fn => %OptimizeMaglevOnNextCall(fn));
testGrowingStore(fn => %OptimizeFunctionOnNextCall(fn));
