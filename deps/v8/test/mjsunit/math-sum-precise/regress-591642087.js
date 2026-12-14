// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

"use strict";

function makeIterator() {
  const values = [1, 2, 3];
  let index = 0;
  return {
    next() {
      if (index < values.length) {
        return { value: values[index++], done: false };
      }
      return { value: undefined, done: true };
    },
  };
}

function withIteratorProperty(proto, descriptor, fn) {
  const original = Object.getOwnPropertyDescriptor(proto, Symbol.iterator);
  try {
    Object.defineProperty(proto, Symbol.iterator, descriptor);
    fn();
  } finally {
    if (original) {
      Object.defineProperty(proto, Symbol.iterator, original);
    } else {
      delete proto[Symbol.iterator];
    }
  }
}

// Per ECMA-262 Math.sumPrecise -> GetIterator -> GetMethod -> GetV and
// GetIteratorFromMethod, primitives must not be eagerly boxed before the
// [Symbol.iterator] lookup or call.
function testPrimitiveStrict(proto, value) {
  // Case 1: Strict-mode [Symbol.iterator] getter returning a strict method.
  let getterThis;
  let methodThis;
  withIteratorProperty(
    proto,
    {
      configurable: true,
      get() {
        getterThis = this;
        return function () {
          methodThis = this;
          return makeIterator();
        };
      },
    },
    () => assertEquals(6, Math.sumPrecise(value)),
  );
  assertSame(value, getterThis, "strict getter receiver");
  assertSame(value, methodThis, "strict method receiver");

  // Case 2: Strict-mode [Symbol.iterator] data method.
  let dataMethodThis;
  withIteratorProperty(
    proto,
    {
      configurable: true,
      writable: true,
      value() {
        dataMethodThis = this;
        return makeIterator();
      },
    },
    () => assertEquals(6, Math.sumPrecise(value)),
  );
  assertSame(value, dataMethodThis, "strict data method receiver");
}

testPrimitiveStrict(Number.prototype, 42);
testPrimitiveStrict(Number.prototype, 1.5);
testPrimitiveStrict(String.prototype, "hi");
testPrimitiveStrict(Boolean.prototype, true);
testPrimitiveStrict(BigInt.prototype, 1n);
testPrimitiveStrict(Symbol.prototype, Symbol("s"));

// Case 3: Proxy on prototype chain receives the unboxed primitive as receiver
// in its `get` trap, and a Proxy method receives it as `thisArg` in `apply`.
(function testProxyReceivers() {
  let proxyGetReceiver;
  let proxyApplyThis;
  const iterProxy = new Proxy(function () {}, {
    apply(target, thisArg, args) {
      proxyApplyThis = thisArg;
      return makeIterator();
    },
  });
  const protoProxy = new Proxy(Object.prototype, {
    get(target, prop, receiver) {
      if (prop === Symbol.iterator) {
        proxyGetReceiver = receiver;
        return iterProxy;
      }
      return Reflect.get(target, prop, receiver);
    },
  });
  const origProto = Object.getPrototypeOf(Number.prototype);
  try {
    Object.setPrototypeOf(Number.prototype, protoProxy);
    assertEquals(6, Math.sumPrecise(42));
  } finally {
    Object.setPrototypeOf(Number.prototype, origProto);
  }
  assertSame(42, proxyGetReceiver, "Proxy get trap receiver");
  assertSame(42, proxyApplyThis, "Proxy apply trap thisArg");
})();

// Case 4: Sloppy-mode cross-realm getter and method must box `this` using the
// callee's realm (OrdinaryCallBindThis), not the caller's realm.
(function testCrossRealmSloppyReceiver() {
  const realm = Realm.create();
  const otherNumberProto = Realm.eval(realm, "Number.prototype");
  const hooks = Realm.eval(
    realm,
    `({
      getterThis: undefined,
      methodThis: undefined,
      makeGetter(makeIterator) {
        const self = this;
        return function() {
          self.getterThis = this;
          return function() {
            self.methodThis = this;
            return makeIterator();
          };
        };
      }
    })`,
  );
  withIteratorProperty(
    Number.prototype,
    {
      configurable: true,
      get: hooks.makeGetter(makeIterator),
    },
    () => assertEquals(6, Math.sumPrecise(42)),
  );
  assertSame(
    otherNumberProto,
    Object.getPrototypeOf(hooks.getterThis),
    "cross-realm sloppy getter boxes in callee realm",
  );
  assertSame(
    otherNumberProto,
    Object.getPrototypeOf(hooks.methodThis),
    "cross-realm sloppy method boxes in callee realm",
  );
})();
