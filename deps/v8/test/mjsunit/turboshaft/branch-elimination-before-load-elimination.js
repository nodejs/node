// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Requires BranchEliminationReducer to run before LoadEliminationPhase so
// LateLoadEliminationAnalyzer does not see the unreachable `o.x = 2` store.
function foo(o, c) {
  o.x = 1;
  c |= 0;
  if (c) {
    if (!c) {
      o.x = 2;
    }
  }
  %TurbofanStaticAssert(o.x === 1);
}

const o = { x: 0 };
%PrepareFunctionForOptimization(foo);
foo(o, 1);
foo(o, 0);
%OptimizeFunctionOnNextCall(foo);
foo(o, 1);
foo(o, 0);
