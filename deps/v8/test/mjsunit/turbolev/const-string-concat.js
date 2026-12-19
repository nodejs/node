// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

function prefix(counter) {
  counter.calls++;
  return "user:";
}
%DisableEagerInlining(prefix);

function key(counter) {
  const result = prefix(counter) + "name";
  // Return the string so escape analysis can't elide the concatenation.
  %TurbofanStaticAssert(result.length === 9);
  return result;
}

const counter = {calls: 0};
%PrepareFunctionForOptimization(prefix);
%PrepareFunctionForOptimization(key);
assertEquals("user:name", key(counter));
%OptimizeFunctionOnNextCall(key);
assertEquals("user:name", key(counter));
assertOptimized(key);
assertEquals(2, counter.calls);

function longKey(counter) {
  // The literal is long enough for the builder to emit NewConsString.
  return prefix(counter) + "configuration";
}

%PrepareFunctionForOptimization(longKey);
assertEquals("user:configuration", longKey(counter));
%OptimizeFunctionOnNextCall(longKey);
const longResult = longKey(counter);
assertOptimized(longKey);
// Comparing the strings can flatten the result.
if (isTurboFanned(longKey)) assertTrue(%StringIsFlat(longResult));
assertEquals("user:configuration", longResult);

function empty() {
  return "";
}
%DisableEagerInlining(empty);

function chainedKey() {
  // The first concat folds to the "name" root after inlining empty().
  const result = "name" + empty() + "\u{1F600}";
  %TurbofanStaticAssert(result.length === 6);
  return result;
}

%PrepareFunctionForOptimization(empty);
%PrepareFunctionForOptimization(chainedKey);
assertEquals("name\u{1F600}", chainedKey());
%OptimizeFunctionOnNextCall(chainedKey);
assertEquals("name\u{1F600}", chainedKey());
assertOptimized(chainedKey);

function dynamicKey(counter, value) {
  const name = empty() + value + empty();
  %TurbofanStaticAssert(name.length === value.length);
  return prefix(counter) + name;
}

%PrepareFunctionForOptimization(dynamicKey);
assertEquals("user:a", dynamicKey(counter, "a"));
%OptimizeFunctionOnNextCall(dynamicKey);
assertEquals("user:bc", dynamicKey(counter, "bc"));
assertOptimized(dynamicKey);

function checkedKey(object, name) {
  // The keyed load records a constant alternative for name.
  const value = object[name];
  const label = name + ":";
  %TurbofanStaticAssert(label.length === 5);
  return label + value;
}

%PrepareFunctionForOptimization(checkedKey);
assertEquals("name:a", checkedKey({name: "a"}, "name"));
%OptimizeFunctionOnNextCall(checkedKey);
assertEquals("name:bc", checkedKey({name: "bc"}, "name"));
assertOptimized(checkedKey);
