// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --harmony-shadow-realm

// CallSite methods look up function names via side-effect-free
// GetDataProperty, which may invoke the JSWrappedFunction name getter. A
// pending termination request must not be turned into an exception there.

let frames;
Error.prepareStackTrace = (e, f) => {
  frames = f;
  return '';
};
function sampleFrame() {
  new Error().stack;
}
const holder = {
  sampleMethod() {
    new Error().stack;
  }
};
sampleFrame();
const fnCallSite = frames[0];
holder.sampleMethod();
const methodCallSite = frames[0];
Error.prepareStackTrace = undefined;

const realm = new ShadowRealm();
const wrapped = realm.evaluate('function customTarget() {}; customTarget');
const boundWrapped = wrapped.bind(null);
delete sampleFrame.name;
Object.setPrototypeOf(sampleFrame, wrapped);
delete holder.sampleMethod.name;
Object.setPrototypeOf(holder.sampleMethod, boundWrapped);

assertEquals('customTarget', fnCallSite.getFunctionName());
assertEquals('bound customTarget', methodCallSite.getFunctionName());
const expectedFn = fnCallSite.toString();
const expectedMethod = methodCallSite.toString();
assertTrue(expectedFn.startsWith('customTarget '));
assertTrue(expectedMethod.startsWith('bound customTarget '));

d8.terminate();
// Avoid calling JS functions until the loop below: their stack checks would
// process the termination request before the CallSite builtins run.
const fnStr = fnCallSite.toString();
const methodStr = methodCallSite.toString();
const fnName = fnCallSite.getFunctionName();
const methodName = methodCallSite.getFunctionName();
if (fnStr !== expectedFn || methodStr !== expectedMethod ||
    fnName !== 'customTarget' || methodName !== 'bound customTarget') {
  throw new Error('Unexpected CallSite result');
}
// Termination happens at the loop's interrupt check.
for (;;) {}
