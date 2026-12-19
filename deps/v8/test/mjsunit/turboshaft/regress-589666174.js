// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const target = 'aaaa_bbbb_cccc_dddd';
const large = 'A'.repeat(50000) + 'B';
globalThis.constGlobal = target;

// Build a ConsString('', target) via TurboFan NewConsString so flattening sets
// cons.first = target (internalized) and cons.second = '' with no ThinString.
function makeEmptyFirstCons(prefix, flag) {
  const s = flag ? prefix : 'xxxx';
  return s + target;
}
%PrepareFunctionForOptimization(makeEmptyFirstCons);
makeEmptyFirstCons('xxxx', true);
makeEmptyFirstCons('yyyy', false);
%OptimizeFunctionOnNextCall(makeEmptyFirstCons);
makeEmptyFirstCons('zzzz', true);

function storeThenCompare(s, trigger, doStore, n) {
  'use strict';
  if (trigger.length === s.length) return false;
  let res = false;
  let lowerLen = 0;
  // Loop peeling evaluates the hoisted ReferenceEqual(s, target) from
  // `constGlobal = s` on iteration 0 (before GC), while iteration 1 triggers
  // a scavenge via `trigger.toLowerCase()` before checking `s === target`.
  // With GC string shortcutting enabled, `s` is rewritten in place to `target`
  // during the scavenge, so the post-GC check passes CheckInternalizedString
  // and reuses the stale pre-GC false result.
  for (let i = 0; i < n; i++) {
    if (i > 0) {
      lowerLen = trigger.toLowerCase().length;
      res = (s === 'aaaa_bbbb_cccc_dddd');
    }
    if (doStore) constGlobal = s;
  }
  return res && lowerLen > 0;
}

%PrepareFunctionForOptimization(storeThenCompare);
assertTrue(storeThenCompare(target, 'AB', true, 2));
assertFalse(storeThenCompare('other', 'AB', false, 2));
%OptimizeFunctionOnNextCall(storeThenCompare);
assertTrue(storeThenCompare(target, 'AB', false, 2));

// 1. ThinString pointing to `target`.
const table = {[target]: 1};
const thin = ['aaaa_', 'bbbb_cccc_dddd'].join('');
table[thin];
%SimulateNewspaceFull();
assertTrue(storeThenCompare(thin, large, false, 2));

// Re-optimize after deopt on the non-internalized string.
%OptimizeFunctionOnNextCall(storeThenCompare);
assertTrue(storeThenCompare(target, 'AB', false, 2));

// 2. Flattened ConsString whose `first` is `target` (no ThinString involved).
const cons = makeEmptyFirstCons('', true);
cons.indexOf('z');
%SimulateNewspaceFull();
assertTrue(storeThenCompare(cons, large, false, 2));
