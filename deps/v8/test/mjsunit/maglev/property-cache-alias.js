// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --expose-gc

// Tests that KnownNodeAspects property caches normalize 1-input non-loop Phi
// aliases created by MergeDeadLoop while keeping optimizer-recorded property
// values type-faithful (not stripped past Number-to-Smi conversions).

(function PropertyCacheThroughPhiAlias() {
  async function f(o) {
    let p = o;
    for (let i = 0; i < 2; i++) {
      if (typeof o === 'number') {
        await 1;
        continue;
      }
      break;
    }
    p.x = 2;
    let a = o.x;
    o.x = 3;
    return a + p.x;
  }

  %PrepareFunctionForOptimization(f);
  assertPromiseResult(f({x: 1}), r => assertEquals(5, r));
  %OptimizeFunctionOnNextCall(f);
  assertPromiseResult(f({x: 1}), r => assertEquals(5, r));
})();

(function PropertyValueKeepConversionCheck() {
  function getZero(x) {
    let a = x | 0;
    for (let i = 0; i < 1; i++) {
      a = (a + 1) | 0;
      a = (a + 2) | 0;
      a = (a + 3) | 0;
      a = (a + 4) | 0;
      a = (a + 5) | 0;
      a = (a + 6) | 0;
      a = (a + 7) | 0;
      a = (a + 8) | 0;
      a = (a + 9) | 0;
      a = (a + 10) | 0;
    }
    return 0;
  }

  function f(ta, o, p, t) {
    ta[t];
    const z = getZero(1);
    o.s = t + z;
    getZero(1);
    p.s2 = o.s;
  }

  function readSmiField(p) {
    return p.s2 + 1;
  }

  const ta = new Int32Array(10);
  const o = {s: 1};
  const p = {s2: 1};

  %PrepareFunctionForOptimization(getZero);
  %PrepareFunctionForOptimization(f);
  %PrepareFunctionForOptimization(readSmiField);
  getZero(1);
  f(ta, o, p, -1);
  f(ta, o, p, 3);
  readSmiField(p);
  %OptimizeFunctionOnNextCall(f);
  %OptimizeFunctionOnNextCall(readSmiField);
  f(ta, o, p, 3);
  gc();
  const fa = new Float64Array([5]);
  f(ta, o, p, fa[0]);
  assertEquals(6, readSmiField(p));
  gc();
  assertEquals(5, p.s2);
})();
