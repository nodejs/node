// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turboshaft-string-concat-escape-analysis

var g = 0;

// 1. Cloned merge block with non-dominating StringConcat leaf input.
// BranchEliminationReducer clones the merge block containing the non-escaping
// StringConcat into both predecessors of `if (x > 0)`. Caching the output
// OpIndex from the first clone violates dominance in the second clone.
function testClonedBlockNonDominatingLeaf(x) {
  let p = "p";
  g = p;
  let s;
  if (x > 0) {
    s = String.fromCharCode(x);
  } else {
    s = String.fromCharCode(x + 1);
  }
  let msg = p + s;
  if (x > 0) {
    g = 1;
    let r = x + 2;
    if (r === 1) {
      globalThis.sink = msg;
      return msg;
    }
    return r;
  } else {
    g = 2;
    let r = x + 3;
    if (r === 1) {
      globalThis.sink = msg;
      return msg;
    }
    return r;
  }
}

%PrepareFunctionForOptimization(testClonedBlockNonDominatingLeaf);
assertEquals(67, testClonedBlockNonDominatingLeaf(65));
assertEquals(-62, testClonedBlockNonDominatingLeaf(-65));
%OptimizeFunctionOnNextCall(testClonedBlockNonDominatingLeaf);
assertEquals(67, testClonedBlockNonDominatingLeaf(65));
assertEquals(-62, testClonedBlockNonDominatingLeaf(-65));
// Trigger deopt on the `x <= 0` clone (r === 1 when x === -2).
assertEquals("p" + String.fromCharCode(-1),
             testClonedBlockNonDominatingLeaf(-2));
assertUnoptimized(testClonedBlockNonDominatingLeaf);

// 2. Cloned merge block where both leaf inputs dominate both clones.
// Without lazy MapToNewGraph resolution, the second clone silently
// rematerializes the first clone's leaf string on deopt.
function testClonedBlockWrongRematerializedString(x) {
  let a = "A";
  let b = "B";
  let p = "p";
  g = a;
  g = b;
  g = p;
  let s;
  if (x > 0) {
    s = a;
  } else {
    s = b;
  }
  let msg = p + s;
  if (x > 0) {
    g = 1;
    let r = x - 1;
    if (r === 1) {
      globalThis.sink = msg;
      return msg;
    }
    return r;
  } else {
    g = 2;
    let r = x + 3;
    if (r === 1) {
      globalThis.sink = msg;
      return msg;
    }
    return r;
  }
}

%PrepareFunctionForOptimization(testClonedBlockWrongRematerializedString);
assertEquals(64, testClonedBlockWrongRematerializedString(65));
assertEquals(-62, testClonedBlockWrongRematerializedString(-65));
%OptimizeFunctionOnNextCall(testClonedBlockWrongRematerializedString);
assertEquals(64, testClonedBlockWrongRematerializedString(65));
assertEquals(-62, testClonedBlockWrongRematerializedString(-65));
assertEquals("pA", testClonedBlockWrongRematerializedString(2));
assertUnoptimized(testClonedBlockWrongRematerializedString);

%ClearFunctionFeedback(testClonedBlockWrongRematerializedString);
%PrepareFunctionForOptimization(testClonedBlockWrongRematerializedString);
assertEquals(64, testClonedBlockWrongRematerializedString(65));
assertEquals(-62, testClonedBlockWrongRematerializedString(-65));
%OptimizeFunctionOnNextCall(testClonedBlockWrongRematerializedString);
assertEquals(64, testClonedBlockWrongRematerializedString(65));
assertEquals(-62, testClonedBlockWrongRematerializedString(-65));
assertEquals("pB", testClonedBlockWrongRematerializedString(-2));
assertUnoptimized(testClonedBlockWrongRematerializedString);

// 3. Post-merge FrameState reachable from both clones.
// Lazy MapToNewGraph resolution must go through VariableReducer to merge the
// leaf values into a Phi at the post-merge block.
function testPostMergeFrameState(x) {
  let a = "A";
  let b = "B";
  let p = "p";
  g = a;
  g = b;
  g = p;
  let s;
  if (x > 0) {
    s = a;
  } else {
    s = b;
  }
  let msg = p + s;
  let r;
  if (x > 0) {
    g = 1;
    r = x - 1;
  } else {
    g = 2;
    r = x + 3;
  }
  if (r === 1) {
    globalThis.sink = msg;
    return msg;
  }
  return r;
}

%PrepareFunctionForOptimization(testPostMergeFrameState);
assertEquals(64, testPostMergeFrameState(65));
assertEquals(-62, testPostMergeFrameState(-65));
%OptimizeFunctionOnNextCall(testPostMergeFrameState);
assertEquals(64, testPostMergeFrameState(65));
assertEquals(-62, testPostMergeFrameState(-65));
assertEquals("pA", testPostMergeFrameState(2));
assertUnoptimized(testPostMergeFrameState);

%ClearFunctionFeedback(testPostMergeFrameState);
%PrepareFunctionForOptimization(testPostMergeFrameState);
assertEquals(64, testPostMergeFrameState(65));
assertEquals(-62, testPostMergeFrameState(-65));
%OptimizeFunctionOnNextCall(testPostMergeFrameState);
assertEquals(64, testPostMergeFrameState(65));
assertEquals(-62, testPostMergeFrameState(-65));
assertEquals("pB", testPostMergeFrameState(-2));
assertUnoptimized(testPostMergeFrameState);
