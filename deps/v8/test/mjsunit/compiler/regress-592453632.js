// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function* genClosure(flag, cond, cond0) {
  let r;
  {
    let x = 1;
    () => x;
    outer: while (true) {
      if (cond0) {
        r = 'a';
        break outer;
      }
      do {
        if (flag) {
          yield x;
          return 'c';
        }
        if (cond) {
          r = 'b';
          break outer;
        }
      } while (1 + 1 === 3);
    }
  }
  let g = function() { return 1; };
  return r;
}

%PrepareFunctionForOptimization(genClosure);
assertEquals({value: 'a', done: true}, genClosure(false, false, true).next());

%OptimizeFunctionOnNextCall(genClosure);
const it1 = genClosure(true, false, false);
assertEquals({value: 1, done: false}, it1.next());
assertEquals({value: 'done', done: true}, it1.return('done'));
