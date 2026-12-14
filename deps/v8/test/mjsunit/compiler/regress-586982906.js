// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan --no-turbolev

(function TestAccessCheckedLoad() {
  const obj = d8.test.createAccessCheckedObject(true);
  obj[0] = "secret";
  Object.freeze(obj);
  d8.test.setAccessPolicy(obj, false);

  function load0(o, doAccess) {
    if (doAccess) return o[0];
    return "ok";
  }
  function opt(doAccess) {
    return load0(obj, doAccess);
  }

  %PrepareFunctionForOptimization(load0);
  %PrepareFunctionForOptimization(opt);
  assertEquals(1, load0([1], true));
  assertEquals(1, load0([1], true));
  assertEquals("ok", opt(false));
  assertEquals("ok", opt(false));

  %OptimizeFunctionOnNextCall(opt);
  assertThrows(() => opt(true), TypeError);
})();

(function TestAccessCheckedHas() {
  const obj = d8.test.createAccessCheckedObject(true);
  obj[0] = "secret";
  Object.freeze(obj);
  d8.test.setAccessPolicy(obj, false);

  function has0(o, doAccess) {
    if (doAccess) return 0 in o;
    return false;
  }
  function opt(doAccess) {
    return has0(obj, doAccess);
  }

  %PrepareFunctionForOptimization(has0);
  %PrepareFunctionForOptimization(opt);
  assertTrue(has0([1], true));
  assertTrue(has0([1], true));
  assertFalse(opt(false));
  assertFalse(opt(false));

  %OptimizeFunctionOnNextCall(opt);
  assertThrows(() => opt(true), TypeError);
})();

(function TestAccessCheckedCrossRealm() {
  const obj = d8.test.createAccessCheckedObject("security-token");
  obj[0] = "secret";
  Object.freeze(obj);

  const realm = Realm.create();
  Realm.shared = obj;
  const OtherTypeError = Realm.eval(realm, "TypeError");

  assertThrows(() => Realm.eval(realm, `
    (() => {
      const target = Realm.shared;
      function load0(o, doAccess) {
        if (doAccess) return o[0];
        return "ok";
      }
      function optLoad(doAccess) {
        return load0(target, doAccess);
      }
      %PrepareFunctionForOptimization(load0);
      %PrepareFunctionForOptimization(optLoad);
      load0([1], true);
      load0([1], true);
      optLoad(false);
      optLoad(false);
      %OptimizeFunctionOnNextCall(optLoad);
      return optLoad(true);
    })()
  `), OtherTypeError);

  assertThrows(() => Realm.eval(realm, `
    (() => {
      const target = Realm.shared;
      function has0(o, doAccess) {
        if (doAccess) return 0 in o;
        return false;
      }
      function optHas(doAccess) {
        return has0(target, doAccess);
      }
      %PrepareFunctionForOptimization(has0);
      %PrepareFunctionForOptimization(optHas);
      has0([1], true);
      has0([1], true);
      optHas(false);
      optHas(false);
      %OptimizeFunctionOnNextCall(optHas);
      return optHas(true);
    })()
  `), OtherTypeError);
})();

(function TestAccessCheckedInterceptorObject() {
  const obj = d8.test.createAccessCheckedInterceptorObject(
      true, () => "intercepted");
  obj[0] = "secret";
  Object.freeze(obj);
  d8.test.setAccessPolicy(obj, false);

  function load0(o, doAccess) {
    if (doAccess) return o[0];
    return "ok";
  }
  function has0(o, doAccess) {
    if (doAccess) return 0 in o;
    return false;
  }
  function optLoad(doAccess) {
    return load0(obj, doAccess);
  }
  function optHas(doAccess) {
    return has0(obj, doAccess);
  }

  %PrepareFunctionForOptimization(load0);
  %PrepareFunctionForOptimization(has0);
  %PrepareFunctionForOptimization(optLoad);
  %PrepareFunctionForOptimization(optHas);
  assertEquals(1, load0([1], true));
  assertEquals(1, load0([1], true));
  assertTrue(has0([1], true));
  assertTrue(has0([1], true));
  assertEquals("ok", optLoad(false));
  assertEquals("ok", optLoad(false));
  assertFalse(optHas(false));
  assertFalse(optHas(false));

  %OptimizeFunctionOnNextCall(optLoad);
  %OptimizeFunctionOnNextCall(optHas);
  assertThrows(() => optLoad(true), TypeError);
  assertThrows(() => optHas(true), TypeError);
})();
