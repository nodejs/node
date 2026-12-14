// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc

// Test that ResumeGenerator clears JSGeneratorObject::input_ to undefined in
// every execution tier (Ignition, Sparkplug, Maglev, TurboFan) so the resumed
// value is not retained by a reachable generator across a subsequent suspend
// or after generator completion (next / return / throw).

function* genSuspend() {
  let x = yield 1;
  x = null;
  yield 2;
}

function* genComplete() {
  let x = yield 1;
  x = null;
  return 2;
}

// Keep all generator objects strongly reachable across GCs so the WeakRef
// checks cannot pass vacuously by collecting the generator itself.
globalThis.keepAlive = [];

async function checkNotRetained(genFn, resumeAction) {
  const g = genFn();
  globalThis.keepAlive.push(g);
  g.next();
  let wr;
  (() => {
    let obj = {payload: new Array(1000).fill(1)};
    wr = new WeakRef(obj);
    resumeAction(g, obj);
  })();
  await gc({type: 'major', execution: 'async'});
  assertEquals(undefined, wr.deref());
}

async function runAllCases() {
  // Generator suspends again at `yield 2`.
  await checkNotRetained(genSuspend, (g, obj) => {
    g.next(obj);
  });
  // Generator completes via final next(), return(), and throw().
  await checkNotRetained(genComplete, (g, obj) => {
    g.next(obj);
  });
  await checkNotRetained(genComplete, (g, obj) => {
    g.return(obj);
  });
  await checkNotRetained(genComplete, (g, obj) => {
    try {
      g.throw(obj);
    } catch (e) {}
  });
}

assertPromiseResult((async () => {
  for (const fn of [genSuspend, genComplete]) {
    %PrepareFunctionForOptimization(fn);
  }

  // Ignition.
  await runAllCases();

  // Sparkplug (baseline).
  if (%IsSparkplugEnabled()) {
    for (const fn of [genSuspend, genComplete]) {
      %CompileBaseline(fn);
    }
    await runAllCases();
  }

  // Maglev.
  if (%IsMaglevEnabled()) {
    for (const fn of [genSuspend, genComplete]) {
      %OptimizeMaglevOnNextCall(fn);
    }
    await runAllCases();
  }

  // TurboFan.
  for (const fn of [genSuspend, genComplete]) {
    %OptimizeFunctionOnNextCall(fn);
  }
  await runAllCases();

  assertTrue(globalThis.keepAlive.length > 0);
})());
