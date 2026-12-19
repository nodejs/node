// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Exceeds NodeBase::kMaxInputs (65535) predecessors on the switch exit,
// forcing Maglev graph building to set should_abort_compilation_.
const cases = [];
for (let i = 0; i < 65536; i++) {
  cases.push(`case ${i}:`);
}
const aborting = new Function(
    'x', `switch (x) { ${cases.join('')} default: return 0; }`);

// Inlined non-eagerly into outer, while eagerly inlining aborting (via the
// heap-number argument) on one branch and buffering a node on the surviving
// trailing return block.
function middle(cond, x) {
  if (cond) aborting(1.5);
  return x + 1;
}

function outer(cond, x) {
  return middle(cond, x);
}

%PrepareFunctionForOptimization(aborting);
%PrepareFunctionForOptimization(middle);
%PrepareFunctionForOptimization(outer);
%DisableEagerInlining(middle);
assertEquals(1, outer(true, 0));
%OptimizeFunctionOnNextCall(outer);
assertEquals(1, outer(true, 0));
assertEquals(2, outer(false, 1));
