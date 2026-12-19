// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import * as self from "./regress-module-namespace-lookup-accessor-tdz.mjs";

const child = Object.create(self);

// Non-exported names, symbols, and already-initialized exports do not throw
// while `y` is in TDZ.
assertEquals(undefined, Object.prototype.__lookupGetter__.call(self, "missing"));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(self, "missing"));
assertEquals(undefined, Object.prototype.__lookupGetter__.call(self, Symbol.toStringTag));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(self, Symbol.toStringTag));
assertEquals(undefined, Object.prototype.__lookupGetter__.call(self, "initialized"));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(self, "initialized"));

// An own accessor shadowing the uninitialized export must not reach `self`.
const shadowing = Object.create(self);
function ownGetter() {}
function ownSetter() {}
Object.defineProperty(shadowing, "y", { get: ownGetter, set: ownSetter });
assertSame(ownGetter, Object.prototype.__lookupGetter__.call(shadowing, "y"));
assertSame(ownSetter, Object.prototype.__lookupSetter__.call(shadowing, "y"));

// __lookupGetter__/__lookupSetter__ call [[GetOwnProperty]], which throws for
// uninitialized exports of a module namespace.
assertThrows(() => Object.getOwnPropertyDescriptor(self, "y"), ReferenceError);
assertThrows(() => Object.prototype.__lookupGetter__.call(self, "y"), ReferenceError);
assertThrows(() => Object.prototype.__lookupSetter__.call(self, "y"), ReferenceError);
assertThrows(() => Object.prototype.__lookupGetter__.call(child, "y"), ReferenceError);
assertThrows(() => Object.prototype.__lookupSetter__.call(child, "y"), ReferenceError);

// Same for array-index export names, which are stored as elements.
assertThrows(() => Object.getOwnPropertyDescriptor(self, "0"), ReferenceError);
assertThrows(() => Object.prototype.__lookupGetter__.call(self, "0"), ReferenceError);
assertThrows(() => Object.prototype.__lookupSetter__.call(self, "0"), ReferenceError);
assertThrows(() => Object.prototype.__lookupGetter__.call(self, 0), ReferenceError);
assertThrows(() => Object.prototype.__lookupSetter__.call(self, 0), ReferenceError);
assertThrows(() => Object.prototype.__lookupGetter__.call(child, "0"), ReferenceError);
assertThrows(() => Object.prototype.__lookupSetter__.call(child, "0"), ReferenceError);

export function initialized() {}
export let y = 42;
export { y as "0" };

// Once initialized, exports are data properties with no getter/setter.
assertEquals(undefined, Object.prototype.__lookupGetter__.call(self, "y"));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(self, "y"));
assertEquals(undefined, Object.prototype.__lookupGetter__.call(child, "y"));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(child, "y"));
assertEquals(undefined, Object.prototype.__lookupGetter__.call(self, "0"));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(self, "0"));
assertEquals(undefined, Object.prototype.__lookupGetter__.call(child, "0"));
assertEquals(undefined, Object.prototype.__lookupSetter__.call(child, "0"));
