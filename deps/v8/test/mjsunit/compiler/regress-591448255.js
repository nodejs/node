// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --max-inlined-bytecode-size-small=0

// Polymorphic property access on String inserts a TypeGuard[String] around the
// receiver before calling the getter. When `id` is inlined before `getter`
// (during JSInliningHeuristic::Finalize), the TypeGuard wraps a constant node
// (HeapConstant or NumberConstant), which is then seen as an operand of JSAdd
// inside the inlined getter.

function getter() {
  "use strict";
  return (this + "world") + ("!" + this);
}

Object.defineProperty(String.prototype, "foo", { get: getter });
Object.defineProperty(Number.prototype, "foo", { value: 42 });

function id(v) {
  return v;
}

function helper(v) {
  return id(v).foo;
}

// Case 1: TypeGuard[String] wrapping a HeapConstant<String>.
function outerString() {
  return helper("hello");
}

// Case 2: TypeGuard[String] wrapping a NumberConstant (in the dead String
// branch of the polymorphic dispatch).
function outerNumber() {
  return helper(1.5);
}

%PrepareFunctionForOptimization(getter);
%PrepareFunctionForOptimization(id);
%PrepareFunctionForOptimization(helper);
%PrepareFunctionForOptimization(outerString);
%PrepareFunctionForOptimization(outerNumber);

helper("hello");
helper(1.5);
assertEquals("helloworld!hello", outerString());
assertEquals(42, outerNumber());

%OptimizeFunctionOnNextCall(outerString);
assertEquals("helloworld!hello", outerString());

%OptimizeFunctionOnNextCall(outerNumber);
assertEquals(42, outerNumber());
