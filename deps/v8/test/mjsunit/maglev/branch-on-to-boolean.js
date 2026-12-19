// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

function toBool(x) {
  const b = !!x;
  if (b) return 1;
  return 2;
}

function notBool(x) {
  const b = !x;
  if (b) return 1;
  return 2;
}

// The boolean is used again after the branch.
function toBoolReused(x) {
  const b = !!x;
  if (b) return b;
  return [b];
}

function notBoolReused(x) {
  const b = !x;
  let r = 0;
  if (b) r = 10;
  return b ? r + 1 : r + 2;
}

const truthy = [1, -1, 0.5, 'a', {}, [], Symbol(), 1n, true, () => 0];
const falsy = [0, -0, NaN, '', null, undefined, false, 0n,
               %GetUndetectable()];

function check() {
  for (const v of truthy) {
    assertEquals(1, toBool(v));
    assertEquals(2, notBool(v));
    assertSame(true, toBoolReused(v));
    assertEquals(2, notBoolReused(v));
  }
  for (const v of falsy) {
    assertEquals(2, toBool(v));
    assertEquals(1, notBool(v));
    assertEquals([false], toBoolReused(v));
    assertEquals(11, notBoolReused(v));
  }
}

const fns = [toBool, notBool, toBoolReused, notBoolReused];
for (const f of fns) %PrepareFunctionForOptimization(f);
check();
for (const f of fns) %OptimizeMaglevOnNextCall(f);
check();
for (const f of fns) assertMaglevved(f);

// Specialized on a known input type.
function smiOnly(x) {
  const b = !(x | 0);
  if (b) return 1;
  return 2;
}
%PrepareFunctionForOptimization(smiOnly);
assertEquals(1, smiOnly(0));
assertEquals(2, smiOnly(7));
%OptimizeMaglevOnNextCall(smiOnly);
assertEquals(1, smiOnly(0));
assertEquals(2, smiOnly(7));
assertEquals(1, smiOnly(0.5));
