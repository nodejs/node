// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function id(v) {
  return v;
}
%NeverOptimizeFunction(id);

function makeDiamond(init) {
  const kDiamonds = 39;
  let body = `${init}\n`;
  for (let i = 0; i < kDiamonds; i++) {
    body += `if (c & ${1 << (i % 30)}) { let t = x; x = y; y = t; }\n`;
  }
  body += 'const readA = () => a;\n';
  body += '%PrepareFunctionForOptimization(readA);\n';
  body += 'const a = x;\n';
  body += 'return readA();\n';
  return new Function('c', 'id', body);
}

// Typed Phi DAG (String): resolved in O(1) via Phi NodeType.
const typed = makeDiamond('let x = "a", y = "b";');
%PrepareFunctionForOptimization(typed);
assertEquals('a', typed(0, id));
assertEquals('b', typed(0x3fffffff, id));
%OptimizeFunctionOnNextCall(typed);
assertEquals('a', typed(0, id));
assertEquals('b', typed(0x3fffffff, id));

// Untyped Phi DAG (Unknown from non-inlined calls): falls back without recursing.
const untyped = makeDiamond('let x = id("a"), y = id("b");');
%PrepareFunctionForOptimization(untyped);
assertEquals('a', untyped(0, id));
assertEquals('b', untyped(0x3fffffff, id));
%OptimizeFunctionOnNextCall(untyped);
assertEquals('a', untyped(0, id));
assertEquals('b', untyped(0x3fffffff, id));
