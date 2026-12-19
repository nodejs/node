// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle --js-defer-import-eval

// JS_BUNDLE_MODULE:deferred1.mjs
Object.defineProperty(globalThis.targetProto, 'addedDuringEval', {
  value: 1,
  enumerable: true,
  configurable: true,
  writable: true,
});
export const m1 = 1;

// JS_BUNDLE_MODULE:deferred2.mjs
delete globalThis.receiver2.b;
export const m2 = 1;

// JS_BUNDLE_MODULE:deferred3.mjs
delete globalThis.receiver3.b;
export const m3 = 1;

// JS_BUNDLE_MODULE_ENTRYPOINT
import defer * as ns1 from './deferred1.mjs';
import defer * as ns2 from './deferred2.mjs';
import defer * as ns3 from './deferred3.mjs';

function forInKeys(object) {
  const keys = [];
  for (const key in object) keys.push(key);
  return keys;
}

// 1. A for-in that evaluates a deferred module must not cache the keys of the
// prototype chain: the module can add a property to a prototype that was
// already visited, and later enumerations have to see it.
globalThis.targetProto = Object.create(ns1);
const proto1 = Object.create(globalThis.targetProto);
const receiver1 = { own: 1 };
Object.setPrototypeOf(receiver1, proto1);

// The property is added while the enumeration is running, so it is not
// guaranteed to show up in this one.
forInKeys(receiver1);
assertArrayEquals(['own', 'addedDuringEval', 'm1'], forInKeys(receiver1));
assertArrayEquals(['own', 'addedDuringEval', 'm1'], forInKeys(receiver1));

const otherReceiver1 = { z: 1 };
Object.setPrototypeOf(otherReceiver1, proto1);
assertArrayEquals(['z', 'addedDuringEval', 'm1'], forInKeys(otherReceiver1));

// 2. The module normalizes the receiver by deleting one of its properties. The
// remaining own properties must still be enumerated. The namespace is the
// direct prototype of the receiver here.
globalThis.receiver2 = { a: 1, b: 2 };
Object.setPrototypeOf(globalThis.receiver2, ns2);
assertArrayEquals(['a', 'm2'], forInKeys(globalThis.receiver2));
assertArrayEquals(['a', 'm2'], forInKeys(globalThis.receiver2));

// 3. Same as above with a receiver that has elements and shadows an export of
// the module. The shadowed key must be enumerated only once.
globalThis.receiver3 = { 0: 1, m3: 2, b: 3 };
Object.setPrototypeOf(globalThis.receiver3, Object.create(ns3));
assertArrayEquals(['0', 'm3'], forInKeys(globalThis.receiver3));
assertArrayEquals(['0', 'm3'], forInKeys(globalThis.receiver3));
