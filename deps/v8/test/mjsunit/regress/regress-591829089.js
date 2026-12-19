// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const secret = "SECRET";

(function TestCallSiteGetTypeName() {
  const childIdx = Realm.createAllowCrossRealmAccess();
  const victim = Realm.eval(childIdx, `
    const obj = d8.test.createAccessCheckedObject("same-context");
    Object.defineProperty(obj.constructor, "name", {
      value: "${secret}",
      configurable: true
    });
    obj;
  `);

  assertThrows(() => { victim.foo; }, TypeError, /no access/);

  const saved = Error.prepareStackTrace;
  Error.prepareStackTrace = (_, frames) => frames[0].getTypeName();
  try {
    assertEquals("Object",
                 (function f() { return new Error().stack; }).call(victim));
    Realm.eval(childIdx, "Object.create(obj);");
    assertEquals("Object",
                 (function f() { return new Error().stack; }).call(victim));
  } finally {
    Error.prepareStackTrace = saved;
  }
})();

(function TestErrorStackFormatting() {
  const childIdx = Realm.create();
  const victim = Realm.eval(childIdx, `
    const obj = d8.test.createAccessCheckedObject("security-token");
    Object.defineProperty(obj.constructor, "name", {
      value: "${secret}",
      configurable: true
    });
    Object.create(obj);
    obj;
  `);

  assertThrows(() => { victim.foo; }, TypeError, /no access/);

  const stack = (function f() { return new Error().stack; }).call(victim);
  assertFalse(stack.includes(secret));
  assertMatches(/at Object\.f/, stack);
})();

(function TestJSONStringify() {
  const victim = d8.test.createAccessCheckedObject(true);
  Object.defineProperty(victim.constructor, "name", {
    value: secret,
    configurable: true
  });
  Object.create(victim);
  const root = { a: victim };
  Object.defineProperty(victim, "b", {
    enumerable: true,
    get() {
      d8.test.setAccessPolicy(victim, false);
      return root;
    }
  });

  assertThrows(() => JSON.stringify(root), TypeError,
               /property 'a' -> object with constructor 'Object'/);
})();
