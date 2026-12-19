// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan

// Element loads and stores whose index is scaled and then offset by the
// array header.

const kLength = 1024;
const smis = [];
const doubles = [];
const objects = [];
for (let i = 0; i < kLength; i++) {
  smis.push(i * 3);
  doubles.push(i + 0.25);
  objects.push({value: i});
}

function loadSmi(array, i) {
  return array[(i * 7) & 1023];
}
function loadDouble(array, i) {
  return array[i >>> 1];
}
function loadObject(array, i) {
  return array[i & 1023].value;
}
function storeSmi(array, i, value) {
  array[(i * 5) & 1023] = value;
}
function storeDouble(array, i, value) {
  array[i >>> 2] = value;
}
function sum(array, length) {
  let total = 0;
  for (let i = 0; i < length; i++) total += array[i];
  return total;
}

function optimize(f, ...args) {
  %PrepareFunctionForOptimization(f);
  f(...args);
  f(...args);
  %OptimizeFunctionOnNextCall(f);
  f(...args);
  assertOptimized(f);
}

optimize(loadSmi, smis, 1);
optimize(loadDouble, doubles, 2);
optimize(loadObject, objects, 3);
optimize(storeSmi, smis.slice(), 1, 0);
optimize(storeDouble, doubles.slice(), 4, 0.5);
optimize(sum, smis, kLength);

for (const i of [0, 1, 146, 147, 1023, 1024, 2047, 0x7fffffff]) {
  assertEquals(((i * 7) & 1023) * 3, loadSmi(smis, i));
  assertEquals((i & 1023), loadObject(objects, i));
}
for (const i of [0, 1, 2, 3, 1022, 2046, 2047]) {
  assertEquals((i >>> 1) + 0.25, loadDouble(doubles, i));
}

const smiCopy = smis.slice();
const doubleCopy = doubles.slice();
for (let i = 0; i < kLength; i++) {
  storeSmi(smiCopy, i, -i);
  storeDouble(doubleCopy, i * 4, i + 0.5);
}
for (let i = 0; i < kLength; i++) {
  // 5 is odd, so (i * 5) & 1023 visits every index once.
  assertEquals(-i, smiCopy[(i * 5) & 1023]);
  assertEquals(i + 0.5, doubleCopy[i]);
}

assertEquals(3 * (kLength - 1) * kLength / 2, sum(smis, kLength));
assertEquals((kLength - 1) * kLength / 2 + kLength / 4, sum(doubles, kLength));
