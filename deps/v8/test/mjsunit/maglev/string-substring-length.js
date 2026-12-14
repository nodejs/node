// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev
// Flags: --maglev-assert

// The length of a substring is computed from its bounds.

function substringLength(s, a, b) {
  return s.substring(a, b).length;
}

function substrLength(s, a, n) {
  return s.substr(a, n).length;
}

function check(f, expected, ...args) {
  assertEquals(expected, f(...args));
}

function test(optimize) {
  %PrepareFunctionForOptimization(substringLength);
  %PrepareFunctionForOptimization(substrLength);
  substringLength('abcdef', 1, 3);
  substrLength('abcdef', 1, 3);
  optimize(substringLength);
  optimize(substrLength);

  check(substringLength, 2, 'abcdef', 1, 3);
  check(substringLength, 0, 'abcdef', 4, 4);
  check(substringLength, 6, 'abcdef', 0, 6);
  // Swapped and clamped bounds.
  check(substringLength, 3, 'abcdef', 5, 2);
  check(substringLength, 6, 'abcdef', -3, 99);
  check(substringLength, 0, 'abcdef', 99, 100);
  check(substringLength, 0, '', 0, 1);
  // A two-byte string.
  check(substringLength, 2, 'ሴ噸骼', 1, 3);

  check(substrLength, 3, 'abcdef', 1, 3);
  check(substrLength, 2, 'abcdef', -2, 5);
  check(substrLength, 0, 'abcdef', 2, -1);
  check(substrLength, 0, 'abcdef', 9, 1);
  check(substrLength, 6, 'abcdef', -99, 99);
}

test(f => %OptimizeMaglevOnNextCall(f));
%DeoptimizeFunction(substringLength);
%DeoptimizeFunction(substrLength);
test(f => %OptimizeFunctionOnNextCall(f));
