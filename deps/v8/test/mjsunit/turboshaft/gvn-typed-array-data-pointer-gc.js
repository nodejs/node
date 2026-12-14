// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan
// Flags: --min-semi-space-size=1 --max-semi-space-size=1

// The data pointer of an on-heap typed array is computed from the address of
// its elements object. Accesses must not share it across an operation that can
// trigger a GC, since that can move the elements.

// An inline allocation between the two accesses.
function incAroundAllocation(ta, n) {
  let keep = null;
  for (let i = 0; i < n; i++) {
    ta[0]++;
    keep = [i];
    ta[1]++;
  }
  return keep;
}

// A loop back edge between the two accesses: the access before the loop
// dominates the one in the loop body, and the allocation follows the latter.
function incAcrossBackEdge(ta, n) {
  let keep = null;
  ta[0] += n;
  for (let i = 0; i < n; i++) {
    ta[1]++;
    keep = [i];
  }
  return keep;
}

// Each call allocates more than half of the new space, so that most calls see
// a scavenge while their typed array is still young.
const kIterations = 20000;

function test(inc) {
  %PrepareFunctionForOptimization(inc);
  inc(new Uint32Array(8), 10);
  %OptimizeFunctionOnNextCall(inc);
  for (let k = 0; k < 20; k++) {
    const ta = new Uint32Array(8);
    inc(ta, kIterations);
    assertEquals(kIterations, ta[0]);
    assertEquals(kIterations, ta[1]);
  }
  assertOptimized(inc);
}

test(incAroundAllocation);
test(incAcrossBackEdge);
