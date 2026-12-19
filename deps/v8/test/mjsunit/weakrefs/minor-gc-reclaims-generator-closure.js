// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --no-incremental-marking --no-single-generation --no-gc-global --handle-weak-ref-weakly-in-minor-gc --no-scavenger-chaos-mode

// Verify that invoking a fresh inner generator closure does not pin the closure
// or its captured context in old space via the generator's initial map.
// Each helper runs once before measurement so any eagerly allocated CallIC
// transitions from a closure target to a FeedbackCell and does not pin the
// measured closure across minor GC.
(async function () {
  function runSyncAndAsync() {
    const syncCaptured = { value: 42 };
    function* syncGen() {
      yield syncCaptured.value;
    }
    const g = syncGen();
    assertEquals(42, g.next().value);
    assertTrue(g.next().done);
    assertSame(syncGen.prototype, Object.getPrototypeOf(g));
    g.extra = 1;
    assertEquals(1, g.extra);

    const asyncCaptured = { value: 99 };
    async function* asyncGen() {
      yield asyncCaptured.value;
    }
    const ag = asyncGen();
    assertSame(asyncGen.prototype, Object.getPrototypeOf(ag));
    ag.extra = 2;
    assertEquals(2, ag.extra);

    return [
      new WeakRef(syncGen),
      new WeakRef(syncCaptured),
      new WeakRef(asyncGen),
      new WeakRef(asyncCaptured),
    ];
  }

  runSyncAndAsync();
  const [weakSyncGen, weakSyncCaptured, weakAsyncGen, weakAsyncCaptured] =
      runSyncAndAsync();

  await gc({ type: 'minor', execution: 'async' });

  assertEquals(undefined, weakSyncGen.deref());
  assertEquals(undefined, weakSyncCaptured.deref());
  assertEquals(undefined, weakAsyncGen.deref());
  assertEquals(undefined, weakAsyncCaptured.deref());

  // Replacing the prototype with an object or primitive must also not retain
  // dead inner closures across minor GC.
  function runReplacedPrototype() {
    const captured = { value: 7 };
    function* gen() {
      yield captured.value;
    }
    assertEquals(7, gen().next().value);
    const customProto = Object.create(Object.getPrototypeOf(gen.prototype));
    gen.prototype = customProto;
    assertSame(customProto, Object.getPrototypeOf(gen()));
    gen.prototype = 123;
    assertSame(Object.getPrototypeOf(function* () {}.prototype),
               Object.getPrototypeOf(gen()));
    return [new WeakRef(gen), new WeakRef(captured)];
  }

  runReplacedPrototype();
  const [weakReplacedGen, weakReplacedCaptured] = runReplacedPrototype();

  await gc({ type: 'minor', execution: 'async' });

  assertEquals(undefined, weakReplacedGen.deref());
  assertEquals(undefined, weakReplacedCaptured.deref());
})();
