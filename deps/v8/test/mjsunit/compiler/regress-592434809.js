// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function loop(o, s, exit) {
  while (true) {
    o.y = s.charCodeAt(0) * 100000 + 12;
    o.z = Math.abs(o.y);
    const v = o.z;
    if (exit) return v;
    for (let j = 0; j < 1; j++) Array.isArray(v);
    exit = true;
  }
}

function victim(o, s, exit) {
  const n = loop(o, s, exit);
  Array.isArray(n);
  return n;
}

const o = {y: '', z: null};
o.y = '!';
o.z = 1;

%PrepareFunctionForOptimization(loop);
%PrepareFunctionForOptimization(victim);
victim(o, '\uffff', false);
victim(o, '\uffff', false);
%OptimizeFunctionOnNextCall(victim);
assertEquals(12, victim(o, '\0', true));
