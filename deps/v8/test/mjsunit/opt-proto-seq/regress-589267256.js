// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --proto-assign-seq-lazy-func-opt --stress-background-compile
// Flags: --stress-flush-code --expose-gc --allow-natives-syntax

// Case 1: Closure slot 0 holds a FeedbackVector whose SFI is bytecode-flushed
// (clearing FeedbackMetadata) before script merge, followed by instantiating a
// merged prototype closure at a non-zero slot.
(function testFlushedSlotZeroBeforeScriptMerge() {
  const source = `
    if (!globalThis.CtorA) {
      let helper = (o) => o.x;
      for (let i = 0; i < 20; i++) helper({x: i});
      helper = null;
      let CtorA = function() {};
      CtorA.prototype.first = (function(o) { return o.y + o.z; });
      CtorA.prototype.second = function() { return 42; };
      globalThis.CtorA = CtorA;
    }
  `;

  Realm.eval(Realm.current(), source);
  for (let i = 0; i < 5; i++) {
    gc({type: 'major'});
  }
  Realm.eval(Realm.current(), source);

  const instance = new globalThis.CtorA();
  assertEquals(30, instance.first({y: 10, z: 20}));
  assertEquals(42, instance.second());
  delete globalThis.CtorA;
})();

// Case 2: Closure slot 0 is re-populated with a live FeedbackVector that has
// fewer feedback slots than the merged prototype closure at a non-zero slot.
(function testLiveSlotZeroFeedbackVectorBeforeInstantiation() {
  const source = `
    if (!globalThis.CtorB) {
      globalThis.keepSameArity = (o) => o.x;
      for (let i = 0; i < 20; i++) globalThis.keepSameArity({x: i});
      let CtorB = function() {};
      CtorB.prototype.compute = (function(o) {
        return o.a + o.b + o.c + o.d + (o.a * o.b);
      });
      CtorB.prototype.extra = function() { return 1; };
      globalThis.CtorB = CtorB;
    }
  `;

  Realm.eval(Realm.current(), source);
  for (let i = 0; i < 5; i++) {
    gc({type: 'major'});
  }
  Realm.eval(Realm.current(), source);
  for (let i = 0; i < 20; i++) {
    globalThis.keepSameArity({x: i});
  }

  const instance = new globalThis.CtorB();
  for (let i = 0; i < 20; i++) {
    assertEquals(16, instance.compute({a: 2, b: 3, c: 4, d: 1}));
  }
  delete globalThis.CtorB;
  delete globalThis.keepSameArity;
})();

// Case 3: Recompiling the enclosing function under block coverage shifts
// closure slot indices; existing lazy prototype closures must keep their
// original slot while a second realm's recompiled call falls back to eager
// instantiation.
(function testClosureSlotShiftAcrossRealms() {
  const src = `
    globalThis.keepTop = %GetFunctionForCurrentFrame();
    globalThis.install = function install(Ctor) {
      try {} catch (e) { let dead = (a, b, c) => a + b + c; }
      Ctor.prototype.first = function() { return 11; };
      Ctor.prototype.second = function(a, b) { return a + b; };
    };
  `;

  Realm.eval(Realm.current(), src);
  function Ctor1() {}
  globalThis.install(Ctor1);
  %ForceFlush(globalThis.install);
  delete globalThis.install;

  %DebugToggleBlockCoverage(true);
  let r2;
  try {
    r2 = Realm.createAllowCrossRealmAccess();
    Realm.eval(r2, src);
    Realm.eval(r2, `
      globalThis.Ctor2 = function() {};
      globalThis.install(globalThis.Ctor2);
    `);
  } finally {
    %DebugToggleBlockCoverage(false);
  }

  assertEquals(11, new Ctor1().first());
  assertEquals(30, new Ctor1().second(10, 20));
  const Ctor2 = Realm.global(r2).Ctor2;
  assertEquals(11, new Ctor2().first());
  assertEquals(70, new Ctor2().second(30, 40));
  delete globalThis.keepTop;
})();
