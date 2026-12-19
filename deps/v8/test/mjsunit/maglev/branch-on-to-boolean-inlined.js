// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --maglev-non-eager-inlining
// Flags: --max-maglev-eager-inlined-bytecode-size=0

// The callee with the branch is larger than the others, so that it is inlined
// after the call that produces the negated value.
function branch(b) {
  let r = 1;
  if (b) {
    r += 10;
  }
  return r + 2;
}

function isPositive(x) {
  return x > 0;
}

function notBoolean(x) {
  const r = isPositive(x);
  const b = !r;
  return branch(b);
}

%PrepareFunctionForOptimization(isPositive);
%PrepareFunctionForOptimization(branch);
%PrepareFunctionForOptimization(notBoolean);
assertEquals(3, notBoolean(1));
assertEquals(13, notBoolean(-1));
%OptimizeMaglevOnNextCall(notBoolean);
assertEquals(3, notBoolean(1));
assertEquals(13, notBoolean(-1));

function getValue(box) {
  return box.v;
}

function notAny(box) {
  const r = getValue(box);
  const b = !r;
  return branch(b);
}

const box1 = {v: 1};
box1.v = 'a';
const box2 = {v: 0};

%PrepareFunctionForOptimization(getValue);
%PrepareFunctionForOptimization(notAny);
assertEquals(3, notAny(box1));
assertEquals(13, notAny(box2));
%OptimizeMaglevOnNextCall(notAny);
assertEquals(3, notAny(box1));
assertEquals(13, notAny(box2));
