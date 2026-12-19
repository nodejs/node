// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Resources: test/mjsunit/harmony/modules-skip-1.mjs

const victimRealm = Realm.create();
Realm.eval(victimRealm, `
function victimSecretFn(cb) {
  return cb();
}
Realm.shared = victimSecretFn;
//# sourceURL=test/mjsunit/harmony/victim_secret.js?token=SECRET_99182
`);
const victimFn = Realm.shared;

function captureEvalOrigin(fn) {
  const prev = Error.prepareStackTrace;
  Error.prepareStackTrace = (err, frames) =>
      frames.map(f => ({isEval: f.isEval(), origin: f.getEvalOrigin()}));
  try {
    return fn();
  } finally {
    Error.prepareStackTrace = prev;
  }
}

// 1. Bound indirect eval invoked directly from a cross-security-token frame
// must not adopt the cross-origin caller's SFI, script URL, or position.
const stackFromEval = victimFn((0, eval).bind(null, "new Error('e').stack"));
assertFalse(/victimSecretFn/.test(stackFromEval), stackFromEval);
assertFalse(/victim_secret\.js/.test(stackFromEval), stackFromEval);
assertFalse(/SECRET_99182/.test(stackFromEval), stackFromEval);

const evalFrames = captureEvalOrigin(
    () => victimFn((0, eval).bind(null, 'new Error().stack')));
assertTrue(evalFrames[0].isEval);
assertEquals('eval at <anonymous> (unknown source)', evalFrames[0].origin);

// 2. Bound Function constructor must likewise not adopt the cross-origin frame.
const buildFn = Function.bind(null, 'return new Error("f").stack;');
const fnFromVictim = victimFn(buildFn);
const stackFromFunction = fnFromVictim();
assertFalse(/victimSecretFn/.test(stackFromFunction), stackFromFunction);
assertFalse(/victim_secret\.js/.test(stackFromFunction), stackFromFunction);

// 3. Dynamic import() inside the bound eval must not use the cross-origin
// caller's script as its referrer base URL.
let resolvedAgainstVictim = false;
await victimFn((0, eval).bind(
    null,
    'import("./modules-skip-1.mjs").then(() => { resolvedAgainstVictim = true; }, () => {})'));
assertFalse(resolvedAgainstVictim);

// 4. When an outer same-origin frame sits below the cross-origin caller,
// GetFunctionFromEval must stop at the cross-origin frame rather than skipping
// past it and misattributing the eval to the outer same-origin frame.
function outerAttackerCaller() {
  return captureEvalOrigin(
      () => victimFn((0, eval).bind(null, 'new Error().stack')));
}
const nestedFrames = outerAttackerCaller();
assertEquals('eval at <anonymous> (unknown source)', nestedFrames[0].origin);
assertFalse(/outerAttackerCaller/.test(nestedFrames[0].origin));

// 5. Same-origin control: indirect eval (direct or via built-in higher-order
// helper) still attributes to the same-origin caller and does not reuse any
// uncached cross-origin script.
const sharedPayload = 'new Error("same").stack';
victimFn((0, eval).bind(null, sharedPayload));

function sameOriginCaller() {
  return (0, eval)(sharedPayload);
}
assertMatches(/eval at sameOriginCaller/, sameOriginCaller());

function sameOriginMapCaller() {
  return ['new Error("map").stack'].map(eval)[0];
}
assertMatches(/eval at sameOriginMapCaller/, sameOriginMapCaller());
