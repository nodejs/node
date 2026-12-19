// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --sparkplug --no-always-sparkplug
// Flags: --random-reshuffle-builtins

// Exercise Sparkplug / Sparkplug+ baseline code invoking reshuffled builtins
// and transitioning embedded feedback across builtin frames.
function Point(x, y) {
  this.x = x;
  this.y = y;
  if (x < 0) {
    gc();
    throw new Error('negative: ' + x);
  }
}

function compute(arr, ctor) {
  const mapped = arr.map((v, i) => new ctor(v, i));
  let sum = 0;
  for (const p of mapped) {
    sum += p.x + p.y;
  }
  return sum;
}

%CompileBaseline(Point);
%CompileBaseline(compute);
assertEquals(9, compute([1, 2, 3], Point));
assertThrows(() => compute([1, -1, 3], Point), Error);

// Baseline embedded-feedback transition (SignedSmall -> Number/String).
function baselineAdd(a, b) { return a + b; }
%CompileBaseline(baselineAdd);
for (let i = 0; i < 20; i++) assertEquals(i + 1, baselineAdd(i, 1));
assertEquals(3.5, baselineAdd(1.25, 2.25));
assertEquals('ab', baselineAdd('a', 'b'));
