// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --maglev
// Flags: --max-turbolev-eager-inlined-bytecode-size=0


const arr = [11, 22, 33];

function my_array() {
  return arr;
}

function inner() {
  for (let i = 0; i < 5; i++);
  return Array.isArray;
}

function my_call(f, arg) {
  return f(arg)
}

function foo() {
  return my_call(inner(), my_array());
}

%PrepareFunctionForOptimization(my_array);
%PrepareFunctionForOptimization(inner);
%PrepareFunctionForOptimization(my_call);
%PrepareFunctionForOptimization(foo);
foo();
foo();

my_call(() => {}, {});

%OptimizeFunctionOnNextCall(foo);
foo();
assertOptimized(foo);

// Inlining makeArray exposes the array allocation to an existing ObjectIsArray.
function makeArray(obj) {
  return [obj.value++];
}

function isArrayAfterInlining(obj) {
  const result = Array.isArray(makeArray(obj));
  %TurbofanStaticAssert(result);
  return result;
}

const obj = {value: 0};
%PrepareFunctionForOptimization(makeArray);
%PrepareFunctionForOptimization(isArrayAfterInlining);
assertTrue(isArrayAfterInlining(obj));
%OptimizeFunctionOnNextCall(isArrayAfterInlining);
assertTrue(isArrayAfterInlining(obj));
assertOptimized(isArrayAfterInlining);
assertEquals(2, obj.value);

// The string's type is enough to fold the check. The object needs a known map.
function makeString(value) {
  return "prefix" + value;
}

function makeObject() {
  return {};
}

function isEitherArrayAfterInlining(value) {
  const stringIsArray = Array.isArray(makeString(value));
  const objectIsArray = Array.isArray(makeObject());
  %TurbofanStaticAssert(stringIsArray === false);
  %TurbofanStaticAssert(objectIsArray === false);
  return stringIsArray || objectIsArray;
}

%PrepareFunctionForOptimization(makeString);
%PrepareFunctionForOptimization(makeObject);
%PrepareFunctionForOptimization(isEitherArrayAfterInlining);
assertFalse(isEitherArrayAfterInlining("a"));
%OptimizeFunctionOnNextCall(isEitherArrayAfterInlining);
assertFalse(isEitherArrayAfterInlining("b"));
assertOptimized(isEitherArrayAfterInlining);

// Folding a constant object must not depend on its map staying stable.
const constantObject = {initial: 1};

function getConstantObject() {
  return constantObject;
}

function isArrayConstantAfterInlining() {
  const result = Array.isArray(getConstantObject());
  %TurbofanStaticAssert(result === false);
  return result;
}

%PrepareFunctionForOptimization(getConstantObject);
%PrepareFunctionForOptimization(isArrayConstantAfterInlining);
assertFalse(isArrayConstantAfterInlining());
%OptimizeFunctionOnNextCall(isArrayConstantAfterInlining);
assertFalse(isArrayConstantAfterInlining());
assertOptimized(isArrayConstantAfterInlining);
constantObject.extra = 2;
assertFalse(isArrayConstantAfterInlining());
assertOptimized(isArrayConstantAfterInlining);

// A proxy can wrap an array, so keep ObjectIsArray after inlining.
const arrayProxy = new Proxy([], {});

function makeProxy() {
  return arrayProxy;
}

function isArrayProxyAfterInlining() {
  return Array.isArray(makeProxy());
}

%PrepareFunctionForOptimization(makeProxy);
%PrepareFunctionForOptimization(isArrayProxyAfterInlining);
assertTrue(isArrayProxyAfterInlining());
%OptimizeFunctionOnNextCall(isArrayProxyAfterInlining);
assertTrue(isArrayProxyAfterInlining());
assertOptimized(isArrayProxyAfterInlining);

// Array.isArray must throw for a revoked proxy even if it is callable.
const {proxy: callableProxy, revoke: revokeCallableProxy} =
    Proxy.revocable(() => {}, {});

function makeCallableProxy() {
  return callableProxy;
}

function isArrayCallableProxyAfterInlining() {
  return Array.isArray(makeCallableProxy());
}

%PrepareFunctionForOptimization(makeCallableProxy);
%PrepareFunctionForOptimization(isArrayCallableProxyAfterInlining);
assertFalse(isArrayCallableProxyAfterInlining());
%OptimizeFunctionOnNextCall(isArrayCallableProxyAfterInlining);
assertFalse(isArrayCallableProxyAfterInlining());
assertOptimized(isArrayCallableProxyAfterInlining);
revokeCallableProxy();
assertThrows(isArrayCallableProxyAfterInlining, TypeError);

function addProperty(x, _a) {
  x.b = 2;
}
%NeverOptimizeFunction(addProperty);

function identity(x) {
  return x;
}

function isArrayStaleMapAfterInlining(x) {
  // Reading x.a establishes a map that the call then makes stale.
  addProperty(x, x.a);
  const result = Array.isArray(identity(x));
  %TurbofanStaticAssert(result === false);
  return result;
}

%PrepareFunctionForOptimization(identity);
%PrepareFunctionForOptimization(isArrayStaleMapAfterInlining);
assertFalse(isArrayStaleMapAfterInlining({a: 1}));
%OptimizeFunctionOnNextCall(isArrayStaleMapAfterInlining);
assertFalse(isArrayStaleMapAfterInlining({a: 1}));
assertOptimized(isArrayStaleMapAfterInlining);
