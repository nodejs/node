// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const victimRealm = Realm.create();
Realm.eval(victimRealm, `
const sessionStore = {
  sk_live_secret_42: null,
};
Realm.shared = {
  invoke(cb) {
    sessionStore.sk_live_secret_42 = cb;
    return sessionStore.sk_live_secret_42();
  },
};
//# sourceURL=http://victim.example/account?code=OAUTH_SECRET_777
`);
const victim = Realm.shared;

// Entering the current realm via bound Function.prototype.call /
// Reflect.construct switches the active NativeContext without pushing a JS
// frame, matching embedder callback dispatch (e.g. Blink event listeners).
const nonCallableTrigger =
    Function.prototype.call.bind(new Proxy(() => {}, {apply: 1}));
const nonCallableConstructTrapTrigger =
    Reflect.construct.bind(null, new Proxy(function() {}, {construct: 1}), []);

// 1. Call-site AST pretty-printing (RenderCallSite) must not re-parse a
// cross-security-token caller frame.
let caught;
try {
  victim.invoke(nonCallableTrigger);
} catch (e) {
  caught = e;
}
assertInstanceof(caught, TypeError);
assertEquals('number 1 is not a function', caught.message);
assertFalse(/sk_live_secret_42/.test(caught.message));
assertFalse(/victim\.example/.test(caught.stack));

caught = undefined;
try {
  victim.invoke(nonCallableConstructTrapTrigger);
} catch (e) {
  caught = e;
}
assertInstanceof(caught, TypeError);
assertEquals('number 1 is not a function', caught.message);
assertFalse(/sk_live_secret_42/.test(caught.message));

// 2. When an outer same-origin caller sits below the cross-origin frame,
// ComputeLocation must stop rather than skipping past the cross-origin frame
// and misattributing the TypeError call site to the outer caller.
function outerAttackerFrame() {
  return victim.invoke(nonCallableTrigger);
}
caught = undefined;
try {
  outerAttackerFrame();
} catch (e) {
  caught = e;
}
assertInstanceof(caught, TypeError);
assertEquals('number 1 is not a function', caught.message);

// 3. Same-origin JS-linkage builtins (e.g. Array.prototype.map, Promise.try)
// must not be skipped by CallPrinter to misattribute internal calls to the
// outer call site.
assertThrows(
    () => [1].map(123), TypeError, 'number 123 is not a function');
let rejectedReason;
Promise.try(123).catch(e => {
  rejectedReason = e;
});
setTimeout(() => {
  assertInstanceof(rejectedReason, TypeError);
  assertEquals('number 123 is not a function', rejectedReason.message);
}, 0);

// 4. Uncaught builtin exception with no top-realm JS frame (Isolate::Throw ->
// Isolate::ComputeLocation) must not attach the cross-origin script URL or
// coordinates to v8::Message / onerror.
let reportedSource = null;
let reportedMessage = null;
globalThis.onerror = function(msg, source, lineno, colno, err) {
  reportedMessage = String(msg);
  reportedSource = String(source);
  return true;
};

const throwingBuiltin = BigInt.prototype.valueOf;
setTimeout(() => victim.invoke(throwingBuiltin), 0);
setTimeout(() => {
  assertNotNull(reportedMessage);
  assertFalse(/victim\.example/.test(reportedSource), reportedSource);
  assertFalse(/OAUTH_SECRET_777/.test(reportedSource), reportedSource);
  assertFalse(/OAUTH_SECRET_777/.test(reportedMessage), reportedSource);
  quit(0);
}, 0);
