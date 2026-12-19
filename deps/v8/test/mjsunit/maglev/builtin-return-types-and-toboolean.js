// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev-assert-types --turbolev

function optimize(f, ...warmup) {
  %PrepareFunctionForOptimization(f);
  for (const args of warmup) f(...args);
  %OptimizeFunctionOnNextCall(f);
}

// Verify static return types propagated via CallKnownJSFunction and
// CallKnownBuiltin across BUILTIN_RETURN_TYPE_MAP families.
(function testBuiltinReturnTypes() {
  const map = new Map([["a", 1]]);
  const set = new Set([1]);
  const wm = new WeakMap();
  const ws = new WeakSet();
  const key = {};
  const ta = new Uint8Array(2);
  const re = /^ab/;
  const d = new Date(123456);
  const p = Promise.resolve(1);

  function exercise(s, n, arr) {
    let acc = 0;
    acc += d.getMilliseconds();
    acc += Math.floor(n) + Math.abs(n) + Math.imul(n, 3) + Math.clz32(n);
    acc += Number(s);
    if (Number.isFinite(n) && Number.isInteger(n) && !Number.isNaN(n) &&
        Number.isSafeInteger(n)) {
      acc += 1;
    }
    acc += Number.parseFloat("1.5") + Number.parseInt("7", 10);
    acc += n.toString().length + n.toString(16).length;
    const sym = Symbol("x");
    acc += sym.toString().length + (sym.valueOf() === sym ? 1 : 0);
    acc += String(n).length;
    acc += s.charCodeAt(0) + s.charAt(0).length;
    const cp = s.codePointAt(100);
    if (cp === undefined) acc += 1;
    acc += s.concat("z").length + String.fromCharCode(65).length +
           String.fromCodePoint(65).length;
    acc += s.indexOf("b") + s.lastIndexOf("b");
    if (s.endsWith("c") && s.includes("b") && s.startsWith("a")) acc += 1;
    acc += s.repeat(2).length + s.slice(0, 2).length + s.substr(0, 1).length +
           s.substring(0, 2).length + s.toString().length +
           s.toLowerCase().length + s.toUpperCase().length +
           s.trim().length + s.trimEnd().length + s.trimStart().length +
           s.valueOf().length;
    if (s[Symbol.iterator]().next()) acc += 1;
    if (arr.entries().next() && arr.keys().next() && arr.values().next()) {
      acc += 1;
    }
    if (ta.entries().next() && ta.keys().next() && ta.values().next()) {
      acc += 1;
    }
    if (ta[Symbol.toStringTag] === "Uint8Array") acc += 1;
    if (Array.isArray(arr) && ArrayBuffer.isView(ta)) acc += 1;
    if (arr.fill(1) && arr.reverse() && arr.slice(0, 1) &&
        arr.map(x => x) && arr.filter(x => x > 0) && arr.splice(0, 0)) {
      acc += 1;
    }
    acc += arr.findIndex(x => x === 1) + arr.indexOf(1) + arr.lastIndexOf(1);
    if (arr.forEach(() => {}) === undefined) acc += 1;
    if (arr.every(x => x === 1) && arr.some(x => x === 1) && arr.includes(1)) {
      acc += 1;
    }
    acc += arr.join(",").length;
    if (arr.concat([3])) acc += 1;
    acc += arr.push(3) + arr.unshift(0);
    acc += Array.prototype.push.call({length: 0}, 1);
    if (Object.assign({}, {x: 1}) && Object.create(null)) acc += 1;
    if (Object.is(n, n) && Object.hasOwn({a: 1}, "a") &&
        Object.prototype.hasOwnProperty.call({a: 1}, "a") &&
        Object.prototype.isPrototypeOf.call(Object.prototype, {})) {
      acc += 1;
    }
    acc += Object.prototype.toString.call({}).length;
    if (p.then(() => {}) && Promise.all([]) && Promise.race([]) &&
        Promise.resolve(2)) {
      acc += 1;
    }
    const rej = Promise.reject(0);
    rej.catch(() => {});
    if (re.compile("^ab") && re.test(s)) acc += 1;
    acc += re.toString().length;
    if (re.exec(s)) acc += 1;
    if (!re.exec("zzz")) acc += 1;
    if (s.match(re)) acc += 1;
    if (!"zzz".match(re)) acc += 1;
    if ((() => {}).bind(null)) acc += 1;
    if (Function.prototype[Symbol.hasInstance].call(Object, {})) acc += 1;
    acc += decodeURI("a%20b").length + decodeURIComponent("a%20b").length +
           encodeURI("a b").length + encodeURIComponent("a b").length +
           escape("a b").length + unescape("a%20b").length;
    if (isFinite(n) && !isNaN(n)) acc += 1;
    if (map.set("b", 2) && map.has("b") && map.entries().next() &&
        map.keys().next() && map.values().next() && map.delete("b")) {
      acc += 1;
    }
    if (map.forEach(() => {}) === undefined) acc += 1;
    if (set.add(2) && set.has(2) && set.entries().next() &&
        set.values().next() && set.delete(2)) {
      acc += 1;
    }
    if (set.forEach(() => {}) === undefined) acc += 1;
    if (wm.set(key, 1) && wm.has(key) && wm.delete(key)) acc += 1;
    if (ws.add(key) && ws.has(key) && ws.delete(key)) acc += 1;
    return acc;
  }

  const expected = exercise("abc", 1, [1, 2]);
  optimize(exercise, ["abc", 1, [1, 2]]);
  assertEquals(expected, exercise("abc", 1, [1, 2]));
})();

// Verify DetectableJSReceiver | Null / Undefined ToBoolean folds, including
// after speculation is disabled (CallKnownBuiltin / CallKnownJSFunction), and
// ensure undetectable values remain falsy while wrappers around them are truthy.
(function testToBooleanFolds() {
  const re = /^ab/;
  function checkExec(r, s) {
    return r.exec(s) ? 1 : 0;
  }
  optimize(checkExec, [re, "abc"], [re, "zzz"]);
  assertEquals(1, checkExec(re, "abc"));
  assertEquals(0, checkExec(re, "zzz"));
  assertEquals(0, checkExec(re, undefined));
  // Re-optimize with CallKnownBuiltin / non-speculative path.
  optimize(checkExec, [re, "abc"], [re, "zzz"]);
  assertEquals(1, checkExec(re, "abc"));
  assertEquals(0, checkExec(re, "zzz"));
  assertEquals(0, checkExec(re, undefined));

  function checkDetectableOrNullish(flag, kind) {
    let v;
    if (flag) {
      v = [1, 2];
    } else if (kind === 0) {
      v = null;
    } else {
      v = undefined;
    }
    return v ? 1 : 0;
  }
  optimize(checkDetectableOrNullish, [true, 0], [false, 0], [false, 1]);
  assertEquals(1, checkDetectableOrNullish(true, 0));
  assertEquals(0, checkDetectableOrNullish(false, 0));
  assertEquals(0, checkDetectableOrNullish(false, 1));

  const undet = %GetUndetectable();
  const proxyUndet = new Proxy(undet, {});
  const boundUndet = Function.prototype.bind.call(undet);
  function checkTruthy(x) {
    return x ? 1 : 0;
  }
  optimize(checkTruthy, [undet], [proxyUndet], [boundUndet], [{}]);
  assertEquals(0, checkTruthy(undet));
  assertEquals(1, checkTruthy(proxyUndet));
  assertEquals(1, checkTruthy(boundUndet));
  assertEquals(1, checkTruthy({}));
})();

// Ensure construct calls (non-undefined new.target) are not typed as primitive
// return values (wrapper objects are truthy).
(function testConstructNotMistyped() {
  function f() {
    const n = new Number(0);
    const s = new String("");
    const b = new Boolean(false);
    const rn = Reflect.construct(Number, [0]);
    const rs = Reflect.construct(String, [""]);
    return (n ? 1 : 0) + (s ? 2 : 0) + (b ? 4 : 0) + (rn ? 8 : 0) +
           (rs ? 16 : 0);
  }
  optimize(f, []);
  assertEquals(31, f());
})();
