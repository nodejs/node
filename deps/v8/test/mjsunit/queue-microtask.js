// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

(function TestQueueMicrotask() {
  const desc = Object.getOwnPropertyDescriptor(globalThis, 'queueMicrotask');
  assertTrue(desc.writable);
  assertTrue(desc.enumerable);
  assertTrue(desc.configurable);
  assertEquals('queueMicrotask', queueMicrotask.name);
  assertEquals(1, queueMicrotask.length);
  assertThrows(() => new queueMicrotask(() => {}), TypeError);
  assertDoesNotThrow(() => queueMicrotask(() => {}));
})();

(function TestQueueMicrotaskNotAFunction() {
  assertThrows(() => queueMicrotask(), TypeError);
  assertThrows(() => queueMicrotask(undefined), TypeError);
  assertThrows(() => queueMicrotask(null), TypeError);
  assertThrows(() => queueMicrotask(1), TypeError);
  assertThrows(() => queueMicrotask('1'), TypeError);
  assertThrows(() => queueMicrotask({}), TypeError);
  assertThrows(() => queueMicrotask([]), TypeError);
  assertThrows(() => queueMicrotask(Symbol()), TypeError);
})();

(function TestQueueMicrotaskOrder() {
  let result = '';
  queueMicrotask(() => result += 'a');
  result += 'b';
  Promise.resolve().then(() => result += 'c');

  %PerformMicrotaskCheckpoint();
  assertEquals('bac', result);
})();

(function TestQueueMicrotaskNested() {
  let result = '';
  queueMicrotask(() => {
    result += 'a';
    queueMicrotask(() => result += 'c');
  });
  result += 'b';

  %PerformMicrotaskCheckpoint();
  assertEquals('bac', result);
})();

(function TestQueueMicrotaskProxyAndBound() {
  let result = '';
  const fn = () => { result += 'p'; };
  const proxy = new Proxy(fn, {});
  const bound = (() => { result += 'b'; }).bind(null);
  const {proxy: revoked, revoke} = Proxy.revocable(() => {}, {});
  revoke();

  const errors = [];
  globalThis.onerror = (msg, src, line, col, err) => { errors.push(err); };

  queueMicrotask(proxy);
  queueMicrotask(bound);
  // Revoked proxy should not crash on enqueue; TypeError happens on run.
  queueMicrotask(revoked);

  %PerformMicrotaskCheckpoint();
  globalThis.onerror = null;
  assertEquals('pb', result);
  assertEquals(1, errors.length);
  assertInstanceof(errors[0], TypeError);
})();
