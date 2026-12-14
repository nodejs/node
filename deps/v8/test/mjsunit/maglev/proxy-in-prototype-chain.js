// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --maglev-inlining

class Base {
  constructor() { this.x = 1; }
}
Object.setPrototypeOf(Base, new Proxy(function() {}, {}));

class Derived extends Base {
  constructor() { super(); }
}

function f() { return new Derived(); }

%PrepareFunctionForOptimization(Derived);
%PrepareFunctionForOptimization(f);
f();
f();
%OptimizeMaglevOnNextCall(f);
const o = f();
assertEquals(1, o.x);
assertMaglevved(f);
