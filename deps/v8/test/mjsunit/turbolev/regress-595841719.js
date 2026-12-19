// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --maglev-assert-types

let hd = [, 2.5];

function helper(x, b, b2, k, p) {
  let out;
  for (let i = 0; ; i++) {
    if (b) {
      let z0 = k < 2 ? 1 : 2.5;
      let v = x * z0;
      out = k < 2 ? v : p;
      if (b2) break;
    }
    if (b2) return 0;
    if (i === 1) return 1;
    let z = k < 2 ? "s" : 1;
    x = z + 0.5;
  }
  hd[0] = out;
}

function main(b, b2, k, p) {
  let r = k & 1;
  return helper(undefined, b, b2, r, p);
}

%PrepareFunctionForOptimization(helper);
%PrepareFunctionForOptimization(main);
helper(1.5, true, true, 0);
helper(1.5, false, false, 5);
main(false, true);
%OptimizeFunctionOnNextCall(main);
assertEquals(0, main(false, true));
assertEquals(undefined, main(true, true, 0));
assertTrue(Number.isNaN(hd[0]));
assertEquals(1, main());
