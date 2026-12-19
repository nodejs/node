// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

function FloorAfterCeil(x) {
  return Math.floor(Math.ceil(x));
}

function RoundAfterFloor(x) {
  return Math.round(Math.floor(x));
}

function TruncAfterRound(x) {
  return Math.trunc(Math.round(x));
}

function Truncate(x) {
  return Math.trunc(x);
}

function CeilAfterTrunc(x) {
  return Math.ceil(Truncate(x));
}

const inputs = [
  1.25, -1.25, 0.5, -0.5, Number.MIN_VALUE, -Number.MIN_VALUE, 0, -0,
  2 ** 53, -(2 ** 53), Infinity, -Infinity, NaN,
];

%DisableEagerInlining(Truncate);
%PrepareFunctionForOptimization(Truncate);
for (const [f, inner] of [
  [FloorAfterCeil, Math.ceil],
  [RoundAfterFloor, Math.floor],
  [TruncAfterRound, Math.round],
  [CeilAfterTrunc, Math.trunc],
]) {
  %PrepareFunctionForOptimization(f);
  for (const x of inputs) assertSame(inner(x), f(x));
  %OptimizeFunctionOnNextCall(f);
  for (const x of inputs) assertSame(inner(x), f(x));
  assertOptimized(f);
}
