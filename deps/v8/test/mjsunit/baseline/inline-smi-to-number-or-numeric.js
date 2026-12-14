// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --sparkplug --sparkplug-inline-smi
// Flags: --no-always-sparkplug

// Checks that baseline code for ToNumber (`+x`) and ToNumeric (`x++`) returns
// correct results and keeps embedded feedback correct with
// --sparkplug-inline-smi.

function getFeedback(f) {
  const feedback = %GetFeedback(f);
  if (feedback === undefined) return undefined;
  // The ToNumber/ToNumeric entry is the first UnaryOp entry in both functions.
  const entry = feedback.find(e => e[0] === 'UnaryOp');
  assertEquals('UnaryOp', entry[0]);
  return entry[1].substring('UnaryOp:'.length);
}

function assertFeedback(expected, f) {
  const actual = getFeedback(f);
  if (actual === undefined) return;
  assertEquals(expected, actual);
}

const valueOfObject = { valueOf() { return 5; } };

// Each function gets unique source so that the compilation cache does not
// share a BytecodeArray (and thus embedded feedback) between test cases.
let counter = 0;

function makeToNumber() {
  return new Function('x', `return +x; // ${counter++}`);
}

function makeToNumeric() {
  // Postfix increment emits ToNumeric followed by Inc; return the ToNumeric
  // result.
  return new Function('x', `return x++; // ${counter++}`);
}

function compileBaseline(f) {
  %CompileBaseline(f);
  assertTrue(isBaseline(f));
}

// ToNumber: SignedSmall feedback, then widening inputs from baseline code.
(function testToNumberFromSignedSmall() {
  const f = makeToNumber();
  assertFeedback('None', f);
  assertEquals(1, f(1));
  assertFeedback('SignedSmall', f);
  compileBaseline(f);

  assertEquals(2, f(2));
  assertFeedback('SignedSmall', f);
  assertEquals(1.5, f(1.5));
  assertFeedback('Number', f);
  assertEquals(-0, f(-0));
  assertEquals(42, f('42'));
  assertFeedback('Any', f);
  assertEquals(5, f(valueOfObject));
  assertEquals(1, f(true));
  assertThrows(() => f(1n), TypeError);
  assertFeedback('Any', f);
  assertEquals(3, f(3));
})();

// ToNumber: Number feedback, then widening inputs from baseline code.
(function testToNumberFromNumber() {
  const f = makeToNumber();
  assertEquals(1.5, f(1.5));
  assertFeedback('Number', f);
  compileBaseline(f);

  assertEquals(1, f(1));
  assertEquals(2.5, f(2.5));
  assertTrue(Object.is(-0, f(-0)));
  assertTrue(Number.isNaN(f(NaN)));
  assertFeedback('Number', f);
  assertThrows(() => f(1n), TypeError);
  assertEquals(5, f(valueOfObject));
  assertFeedback('Any', f);
  assertEquals(2.5, f(2.5));
})();

// ToNumber: Any feedback.
(function testToNumberFromAny() {
  const f = makeToNumber();
  assertEquals(42, f('42'));
  assertFeedback('Any', f);
  compileBaseline(f);

  assertEquals(1, f(1));
  assertEquals(1.5, f(1.5));
  assertEquals(7, f('7'));
  assertFeedback('Any', f);
})();

// ToNumeric: SignedSmall feedback, then widening inputs from baseline code.
(function testToNumericFromSignedSmall() {
  const f = makeToNumeric();
  assertEquals(1, f(1));
  assertFeedback('SignedSmall', f);
  compileBaseline(f);

  assertEquals(2, f(2));
  assertFeedback('SignedSmall', f);
  assertEquals(1.5, f(1.5));
  assertFeedback('Number', f);
  assertEquals(1n, f(1n));
  assertFeedback('Any', f);
  assertEquals(42, f('42'));
  assertEquals(5, f(valueOfObject));
  assertEquals(3, f(3));
  assertFeedback('Any', f);
})();

// ToNumeric: BigInt feedback widens to Any once a Smi is seen.
(function testToNumericFromBigInt() {
  const f = makeToNumeric();
  assertEquals(1n, f(1n));
  assertFeedback('BigInt', f);
  compileBaseline(f);

  assertEquals(2n, f(2n));
  assertFeedback('BigInt', f);
  assertEquals(1, f(1));
  assertFeedback('Any', f);
})();

// ToNumeric: Number feedback, then non-Number inputs from baseline code.
(function testToNumericFromNumber() {
  const f = makeToNumeric();
  assertEquals(1.5, f(1.5));
  assertFeedback('Number', f);
  compileBaseline(f);

  assertEquals(1, f(1));
  assertEquals(2.5, f(2.5));
  assertTrue(Object.is(-0, f(-0)));
  assertFeedback('Number', f);
  assertEquals(1n, f(1n));
  assertFeedback('Any', f);
  assertEquals(5, f(valueOfObject));
  assertEquals(2.5, f(2.5));
})();
