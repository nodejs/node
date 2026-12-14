// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Test that a host C-stack overflow in simulator builds does not leave
// StackGuard::jslimit_ in a stale non-interrupt state before a Wasm stack
// switch.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addFunction('test', kSig_i_v).addBody([kExprI32Const, 42]).exportFunc();
const instance = builder.instantiate();
const promising_test = WebAssembly.promising(instance.exports.test);

// Pre-compile a small RegExp (<= 32 registers) so its JIT code elides the
// entry jslimit_ check on simulator entry and returns cleanly even when the
// host C stack has crossed real_climit_.
const re = /a|b/g;
re.exec('a');

function trigger() {
  'c'.replace(re, () => {});
  promising_test();
}

function parseRecurse(b) {
  if (b === 0) {
    trigger();
    return 0;
  }
  return JSON.parse('{"a":1}', (k, v) => {
    if (k === 'a') return parseRecurse(b - 1);
    return v;
  });
}

function stringifyRecurse(a, b) {
  if (a === 0) {
    return parseRecurse(b);
  }
  return JSON.stringify({
    toJSON() {
      return stringifyRecurse(a - 1, b);
    }
  });
}

// Binary-search the maximum JSON.parse recursion depth before hitting the
// stack limit.
let low = 0;
let high = 500;
while (low < high) {
  const mid = Math.floor((low + high + 1) / 2);
  try {
    stringifyRecurse(0, mid);
    low = mid;
  } catch (e) {
    high = mid - 1;
  }
}

// Sweep combinations of JSON.stringify and JSON.parse depths around the C++
// stack limit to land precisely in the window where NativeRegExpMacroAssembler
// crosses real_climit_ without Execution::Invoke throwing first.
for (let a = 0; a <= 5; a++) {
  const b_guess = low - a;
  for (let b = b_guess + 2; b >= b_guess - 5 && b >= 0; b--) {
    try {
      stringifyRecurse(a, b);
    } catch (e) {}
  }
}
