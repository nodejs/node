// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev --turbolev-regexp-quick-check

function optimize(f, ...warmup) {
  %PrepareFunctionForOptimization(f);
  for (const args of warmup) f(...args);
  %OptimizeFunctionOnNextCall(f);
}

function makeSlice(s) {
  return ("0123456789ABCDEF" + s).slice(16);
}

// Re-optimizing after a non-string deopt (kDisallowSpeculation) still handles
// strings (quick-check reject & match) and non-strings (coercion, side effects,
// throwing Symbol) without deopting again.
(function testExecAfterNonStringDeopt() {
  function exec(re, s) {
    re.lastIndex = 0;
    const m = re.exec(s);
    return m ? m[0].length : 0;
  }

  const re = /^ba/;
  optimize(exec, [re, "pyvpx"], [re, "bar"]);
  assertEquals(0, exec(re, "pyvpx"));
  assertEquals(2, exec(re, "bar"));

  // Trigger non-string eager deopt to disable speculation on re.exec.
  assertEquals(0, exec(re, undefined));

  // Re-optimize with speculation disabled.
  optimize(exec, [re, "pyvpx"], [re, "bar"]);
  assertEquals(0, exec(re, "pyvpx"));
  assertEquals(2, exec(re, "bar"));
  assertEquals(0, exec(re, makeSlice("pyvpx")));
  assertEquals(2, exec(re, makeSlice("bar")));
  assertEquals(0, exec(re, "py\u1234px"));
  assertEquals(2, exec(re, "ba\u1234"));
  assertEquals(0, exec(re, ""));
  assertEquals(0, exec(re, undefined));
  assertEquals(2, exec(/^un/, undefined));
  assertEquals(2, exec(/^12/, 123));
  assertOptimized(exec);

  // Side-effecting toString that mutates lastIndex and transitions receiver map.
  const reMut = /^ba/g;
  const evil = {
    toString() {
      reMut.lastIndex = 2;
      reMut.expando = 1;
      return "xxba";
    },
  };
  assertEquals(0, exec(reMut, evil));
  assertEquals(0, reMut.lastIndex);
  assertEquals(1, reMut.expando);

  // Global regex matching at index mutated by toString.
  const reMut2 = /ba/g;
  const evil2 = {
    toString() {
      reMut2.lastIndex = 2;
      reMut2.extra = 42;
      return "xxba";
    },
  };
  assertEquals(2, exec(reMut2, evil2));
  assertEquals(4, reMut2.lastIndex);

  // Symbol throws TypeError via ToString.
  assertThrows(() => exec(re, Symbol("x")), TypeError);
})();

// Same for RegExp.prototype.test, including global lastIndex reset.
(function testTestAfterNonStringDeopt() {
  function runTest(re, s) {
    re.lastIndex = 0;
    return re.test(s);
  }

  const re = /^ba/;
  optimize(runTest, [re, "pyvpx"], [re, "bar"]);
  assertFalse(runTest(re, "pyvpx"));
  assertTrue(runTest(re, "bar"));

  assertFalse(runTest(re, undefined));

  optimize(runTest, [re, "pyvpx"], [re, "bar"]);
  assertFalse(runTest(re, "pyvpx"));
  assertTrue(runTest(re, "bar"));
  assertFalse(runTest(re, undefined));
  assertTrue(runTest(/^un/, undefined));
  assertTrue(runTest(/^42/, 42));
  assertOptimized(runTest);

  const reGlobal = /^ba/g;
  assertTrue(runTest(reGlobal, "bar"));
  assertEquals(2, reGlobal.lastIndex);
  assertFalse(runTest(reGlobal, "zzz"));
  assertEquals(0, reGlobal.lastIndex);
})();

// Fresh regexp literal on the non-speculative path.
(function testFreshLiteralAfterNonStringDeopt() {
  function f(s) {
    const m = /^abcd/.exec(s);
    return m ? m[0] : null;
  }
  optimize(f, ["abcd"], ["zzzz"]);
  assertEquals("abcd", f("abcdef"));
  assertNull(f("zzzz"));
  assertNull(f(undefined));

  optimize(f, ["abcd"], ["zzzz"]);
  assertEquals("abcd", f("abcdef"));
  assertNull(f("zzzz"));
  assertNull(f(makeSlice("zzzz")));
  assertEquals("abcd", f(makeSlice("abcdef")));
  assertNull(f(undefined));
  assertEquals("abcd", f({toString() { return "abcdef"; }}));
  assertOptimized(f);
})();

// Exception handler (try/catch) around the non-speculative fallback call.
(function testTryCatchAroundFallback() {
  function f(re, s) {
    re.lastIndex = 0;
    try {
      const m = re.exec(s);
      return m ? m[0] : "none";
    } catch (e) {
      return "caught:" + e.name;
    }
  }
  const re = /^ab/;
  const throwRange = {
    toString() {
      re.lastIndex = 7;
      throw new RangeError("boom");
    },
  };
  optimize(f, [re, "abc"], [re, "zzz"]);
  assertEquals("none", f(re, undefined));

  // Warm up the catch block so Maglev emits a live exception handler rather
  // than lazy-deopting on throw.
  optimize(f, [re, "abc"], [re, "zzz"], [re, Symbol("w")], [re, throwRange]);
  assertEquals("ab", f(re, "abc"));
  assertEquals("none", f(re, "zzz"));
  assertEquals("caught:TypeError", f(re, Symbol("s")));
  assertEquals("caught:RangeError", f(re, throwRange));
  assertEquals(7, re.lastIndex);
  assertOptimized(f);
})();

// Optimizer-side reduction (CallKnownBuiltin) after non-eager inlining clears
// and restores known lastIndex / map facts, with speculation disabled.
(function testOptimizerSideNonSpeculativeReduction() {
  function helper(x) {
    let s = 0;
    for (let i = 0; i < 4; i++) s += (x + i) | 0;
    return s;
  }
  function f(re, s, x) {
    re.lastIndex = 0;
    const h = helper(x);
    const m = re.exec(s);
    return h + (m ? m[0].length : 0);
  }
  %PrepareFunctionForOptimization(helper);
  const re = /^ba/;
  optimize(f, [re, "bar", 1], [re, "zzz", 2]);
  assertEquals(10, f(re, undefined, 1));

  optimize(f, [re, "bar", 1], [re, "zzz", 2]);
  assertEquals(12, f(re, "bar", 1));
  assertEquals(10, f(re, "zzz", 1));
  assertEquals(10, f(re, undefined, 1));
  assertEquals(12, f(/^un/, undefined, 1));
  assertOptimized(f);
})();

// Negative and non-Smi lastIndex (both parameter and direct constant stores)
// must not be treated as valid non-negative Smi when speculation is disabled.
(function testInvalidLastIndexAfterDeopt() {
  function execWithLastIndex(re, li, s) {
    re.lastIndex = li;
    return re.exec(s);
  }
  const re = /a/g;
  optimize(execWithLastIndex, [re, 0, "a"]);
  assertNull(execWithLastIndex(re, 0, undefined));

  optimize(execWithLastIndex, [re, -1, "a"]);
  assertEquals(0, execWithLastIndex(re, -1, "a").index);
  assertEquals(1, execWithLastIndex(re, 1.5, "ba").index);
  assertEquals(0, execWithLastIndex(re, -0, "a").index);

  function execNegConst(r, s) {
    r.lastIndex = -1;
    return r.exec(s);
  }
  optimize(execNegConst, [re, "a"]);
  assertNull(execNegConst(re, undefined));
  optimize(execNegConst, [re, "a"]);
  assertEquals(0, execNegConst(re, "a").index);

  function execFloatConst(r, s) {
    r.lastIndex = 1.5;
    return r.exec(s);
  }
  optimize(execFloatConst, [re, "ba"]);
  assertNull(execFloatConst(re, undefined));
  optimize(execFloatConst, [re, "ba"]);
  assertEquals(1, execFloatConst(re, "ba").index);

  function execNegZeroConst(r, s) {
    r.lastIndex = -0;
    return r.exec(s);
  }
  optimize(execNegZeroConst, [re, "a"]);
  assertNull(execNegZeroConst(re, undefined));
  optimize(execNegZeroConst, [re, "a"]);
  assertEquals(0, execNegZeroConst(re, "a").index);

  function execLargeHeapNumberConst(r, s) {
    r.lastIndex = 0x80000000;
    return r.exec(s);
  }
  optimize(execLargeHeapNumberConst, [re, "a"]);
  assertNull(execLargeHeapNumberConst(re, undefined));
  optimize(execLargeHeapNumberConst, [re, "a"]);
  assertNull(execLargeHeapNumberConst(re, "a"));
  assertEquals(0, re.lastIndex);
})();

// Non-speculative reduction with a statically known String subject skips the
// runtime string check and takes the fast path directly.
(function testKnownStringSubjectNonSpeculative() {
  function execHelper(re, s) {
    re.lastIndex = 0;
    const m = re.exec(s);
    return m ? m[0] : null;
  }
  const re = /^ba/;
  optimize(execHelper, [re, "bar"], [re, "zzz"]);
  // Disable speculation on execHelper's re.exec call slot.
  assertNull(execHelper(re, undefined));

  function caller(r, x) {
    return execHelper(r, String(x));
  }
  optimize(caller, [re, "bar"], [re, "zzz"], [re, 123], [re, undefined]);
  assertEquals("ba", caller(re, "bar"));
  assertNull(caller(re, "zzz"));
  assertNull(caller(re, undefined));
  assertEquals("un", caller(/^un/, undefined));
  assertOptimized(caller);
})();

// Cross-realm RegExp.prototype.exec calls must stay clean.
(function testCrossRealmExec() {
  if (typeof Realm === "undefined") return;
  const other = Realm.create();
  const otherExec = Realm.eval(other, "RegExp.prototype.exec");
  const otherRe = Realm.eval(other, "/^ba/");
  function callOtherExec(re, s) {
    re.lastIndex = 0;
    const m = otherExec.call(re, s);
    return m ? m[0] : null;
  }
  optimize(callOtherExec, [/^ba/, "bar"], [/^ba/, "zzz"]);
  assertEquals("ba", callOtherExec(/^ba/, "bar"));
  assertNull(callOtherExec(/^ba/, undefined));
  assertEquals("ba", callOtherExec(otherRe, "bar"));
  assertNull(callOtherExec(otherRe, undefined));
})();
