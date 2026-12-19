// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Test that MaglevReducer::TryFoldReferenceEqual does not unwrap
// CheckedInternalizedString to a non-internalized string constant that is later
// turned into a ThinString pointing to the compared internalized string.

function makeNonInternalized(suffix) {
  return 'thin_string_repro_' + suffix;
}

function internalize(s) {
  const o = {};
  o[s] = 1;
}
%NeverOptimizeFunction(internalize);

const nonInternalized = makeNonInternalized('target_value');
const internalized = 'thin_string_repro_target_value';

let enabled = true;

function check(s) {
  if (enabled) {
    internalize(s);
    if (s === internalized) return true;
    return false;
  }
  return false;
}

function foo() {
  return check(nonInternalized);
}

%PrepareFunctionForOptimization(check);
%PrepareFunctionForOptimization(foo);

// Collect InternalizedString feedback for `===` in check().
check('other');
check(internalized);

// Collect call feedback for foo() -> check() without internalizing the
// non-internalized string before compilation.
enabled = false;
assertFalse(foo());
assertFalse(foo());

enabled = true;
%OptimizeFunctionOnNextCall(foo);
assertTrue(foo());
