// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --maglev-verify-dominance

const holder = {};

function uncalled() {}

function* gen(exit1, exit2) {
  // Missing along the outer loop's backedge after resuming inside the loop,
  // which triggers a revisit of the outer loop in escape analysis.
  let outer_obj = {};

  for (let i = 0; i < 1; i++) {
    // Folds to an unconditional deopt once `holder.deopt = true` is set,
    // leaving the inner resumable loop with only its backedge predecessor.
    if (holder.deopt) uncalled();

    while (true) {
      if (exit1) break;
      yield;
      let obj = {f: 1};
      if (exit2) break;
      obj.f = {};
    }
  }
}

%PrepareFunctionForOptimization(gen);
let g = gen(false, false);
assertEquals({value: undefined, done: false}, g.next());
assertEquals({value: undefined, done: false}, g.next());

g = gen(false, true);
assertEquals({value: undefined, done: false}, g.next());
assertEquals({value: undefined, done: true}, g.next());

let suspended = gen(false, true);
assertEquals({value: undefined, done: false}, suspended.next());

holder.deopt = true;

%OptimizeFunctionOnNextCall(gen);
gen(false, false);
assertEquals({value: undefined, done: true}, suspended.next());
