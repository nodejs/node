// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

// Fresh regexp literals with and without the global and sticky flags, which
// decide whether exec needs the regexp or only its data.

function test(s) {
  return /a+/.test(s);
}
function testGlobal(s) {
  return /a+/g.test(s);
}
function testSticky(s) {
  return /a+/y.test(s);
}
function exec(s) {
  return /(a+)(b)?/.exec(s);
}
function execGlobal(s) {
  return /(a+)(b)?/g.exec(s);
}
function execSticky(s) {
  return /(a+)(b)?/y.exec(s);
}
function match(s) {
  return s.match(/(a+)(b)?/);
}
function matchGlobal(s) {
  return s.match(/a+/g);
}
function matchSticky(s) {
  return s.match(/(a+)(b)?/y);
}
function execNamed(s) {
  return /(?<as>a+)/.exec(s);
}
function execIndices(s) {
  return /a+/d.exec(s);
}

function check() {
  for (const f of [test, testGlobal]) {
    assertTrue(f('xaay'));
    assertFalse(f('xy'));
  }
  assertTrue(testSticky('aay'));
  assertFalse(testSticky('xaay'));

  for (const f of [exec, execGlobal, match]) {
    const m = f('xaay');
    assertEquals(['aa', 'aa', undefined], m);
    assertEquals(1, m.index);
    assertEquals('xaay', m.input);
    assertEquals(undefined, m.groups);
    assertEquals(['ab', 'a', 'b'], f('ab'));
    assertNull(f('xy'));
  }
  for (const f of [execSticky, matchSticky]) {
    assertEquals(['aa', 'aa', undefined], f('aay'));
    assertNull(f('xaay'));
  }
  assertEquals(['aa', 'a'], matchGlobal('xaaya'));
  assertNull(matchGlobal('xy'));

  assertEquals('aa', execNamed('xaay').groups.as);
  assertNull(execNamed('xy'));
  assertEquals([[1, 3]], execIndices('xaay').indices);
  assertNull(execIndices('xy'));
}

const functions = [
  test, testGlobal, testSticky, exec, execGlobal, execSticky, match,
  matchGlobal, matchSticky, execNamed, execIndices
];
for (const f of functions) %PrepareFunctionForOptimization(f);
check();
check();
for (const f of functions) %OptimizeMaglevOnNextCall(f);
check();
for (const f of functions) assertTrue(isMaglevved(f));
