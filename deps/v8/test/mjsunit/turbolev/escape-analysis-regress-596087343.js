// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --concurrent-recompilation --no-jitless
// Flags: --no-disable-optimizing-compilers --turbofan

// Give the {a, b} object literal boilerplate map a double field `a`.
const holder = { a: 1.5, b: 1 };
let materialized;

function inspect() {
  // Reading inlinedCallee.arguments[0] materializes the captured
  // HeapNumber(1.0) into MaterializedObjectStore and triggers lazy deopt.
  materialized = inlinedCallee.arguments[0];
}

function inlinedCallee() {
  inspect();
}

function materializeSmiHeapNumber() {
  const literal = { a: 1, b: 1 };
  // Non-literal operands avoid parser folding so background compilation pauses
  // between reading the double-field boilerplate and loading `a`.
  const left = 'hello_';
  const right = 'world_';
  const concat = left + right;
  const value = literal.a;
  inlinedCallee(value);
}

%PrepareFunctionForOptimization(inspect);
%PrepareFunctionForOptimization(inlinedCallee);
%PrepareFunctionForOptimization(materializeSmiHeapNumber);
materializeSmiHeapNumber();
materializeSmiHeapNumber();

%BlockAt('ConcurrentConcatenateStrings', 10000);
%OptimizeFunctionOnNextCall(materializeSmiHeapNumber, 'concurrent');
materializeSmiHeapNumber();
const blocked = %WaitUntilBlocked('ConcurrentConcatenateStrings', 10000);
// Generalize field `a` from Double to Tagged mid-compilation so loading
// `literal.a` forwards to the virtual HeapNumber(1.0) box.
holder.a = 'tagged';
const resumed = %Resume('ConcurrentConcatenateStrings');
%FinalizeOptimization();
assertTrue(blocked);
assertTrue(resumed);

materializeSmiHeapNumber();
assertUnoptimized(materializeSmiHeapNumber);
assertEquals(1, materialized);
