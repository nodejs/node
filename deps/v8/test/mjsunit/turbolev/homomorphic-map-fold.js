// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan --homomorphic-ic
// Flags: --max-valid-polymorphic-map-count=4

'use strict';

class Base {
  constructor(origin) {
    this._origin = origin;
  }
  get origin() {
    return this._origin;
  }
}

// Create >4 subclasses so `this._origin` becomes a homomorphic IC.
const classes = [];
for (let i = 0; i < 6; i++) {
  class Sub extends Base {
    constructor(origin, extra) {
      super(origin);
      this['f' + i] = extra;
    }
  }
  classes.push(Sub);
}

const C0 = classes[0];
const C1 = classes[1];

const originGetter =
    Object.getOwnPropertyDescriptor(Base.prototype, 'origin').get;
%PrepareFunctionForOptimization(originGetter);
for (let i = 0; i < classes.length; i++) {
  const inst = new classes[i]({id: i}, i);
  assertEquals(i, inst.origin.id);
}

// 1a. Builder direct PropertyAccessInfo path on a known monomorphic map.
function readKnownMono(o) {
  let tag = o.f0;
  return o.origin.id + tag;
}
%PrepareFunctionForOptimization(readKnownMono);
assertEquals(10, readKnownMono(new C0({id: 3}, 7)));
assertEquals(10, readKnownMono(new C0({id: 3}, 7)));
%OptimizeFunctionOnNextCall(readKnownMono);
assertEquals(15, readKnownMono(new C0({id: 5}, 10)));
assertOptimized(readKnownMono);
assertEquals(NaN, readKnownMono(new C1({id: 5}, 10)));
assertThrows(() => readKnownMono(42), TypeError);

// 1b. Builder direct load when known map has `x` at a different offset than
// the homomorphic IC (stays optimized here; deopts with wrong map without CL).
const xClasses = [];
for (let i = 0; i < 6; i++) {
  xClasses.push(new Function('v', `this.x = v; this.u${i} = ${i};`));
}
function DiffOffset(v, e) {
  this.pad = e;
  this.x = v;
}
function readX(o) {
  return o.x;
}
function readDiffOffset(o) {
  let k = o.pad;
  return readX(o) + k;
}
%PrepareFunctionForOptimization(readX);
%PrepareFunctionForOptimization(readDiffOffset);
for (let i = 0; i < 3; i++) {
  assertEquals(42, readDiffOffset(new DiffOffset(40, 2)));
}
%ClearFunctionFeedback(readX);
%PrepareFunctionForOptimization(readX);
for (let i = 0; i < xClasses.length; i++) readX(new xClasses[i](i));
%OptimizeFunctionOnNextCall(readDiffOffset);
assertEquals(42, readDiffOffset(new DiffOffset(40, 2)));
assertOptimized(readDiffOffset);

// 2a. set_check_type tightening (check heapobj -> no heapobj check) in
// MaglevGraphOptimizer after non-eagerly inlining a producer returning a known
// HeapObject without known maps.
function makeC0NonEager(id, extra) {
  let a = extra + 1;
  let b = extra + 2;
  let c = a - 1;
  let d = b - 2;
  return new C0(id, d + c - extra);
}
function readAfterNonEager(id, extra) {
  const o = makeC0NonEager(id, extra);
  return readOrigin(o);
}
function readOrigin(o) {
  return o._origin;
}
%PrepareFunctionForOptimization(Base);
%PrepareFunctionForOptimization(C0);
%PrepareFunctionForOptimization(makeC0NonEager);
%PrepareFunctionForOptimization(readOrigin);
%PrepareFunctionForOptimization(readAfterNonEager);
for (let i = 0; i < classes.length; i++) {
  assertEquals(i, readOrigin(new classes[i](i, i)));
}
for (let i = 0; i < 3; i++) {
  assertEquals(11, readAfterNonEager(11, 2));
}
%OptimizeFunctionOnNextCall(readAfterNonEager);
assertEquals(19, readAfterNonEager(19, 3));
assertOptimized(readAfterNonEager);

// 2b. Observable optimizer fold -> Done: non-eager producer returning an array
// literal into a homomorphic `.length` load at the same in-object word offset
// (word 3). Without folding this deopts because JSArray is not in the cache.
const lenClasses = [];
for (let i = 0; i < 6; i++) {
  lenClasses.push(new Function('n', `this.length = n; this.l${i} = ${i};`));
}
function readLen(o) {
  return o.length;
}
function makeArrNonEager(a, b) {
  let x = a + 1;
  let y = b + 2;
  let z = x - 1;
  let w = y - 2;
  return [z, w, x + y];
}
function readArrLenNonEager(a, b) {
  const arr = makeArrNonEager(a, b);
  return readLen(arr);
}
%PrepareFunctionForOptimization(makeArrNonEager);
%PrepareFunctionForOptimization(readLen);
%PrepareFunctionForOptimization(readArrLenNonEager);
for (let i = 0; i < 3; i++) {
  assertEquals(3, readArrLenNonEager(1, 2));
}
%ClearFunctionFeedback(readLen);
%PrepareFunctionForOptimization(readLen);
for (let i = 0; i < lenClasses.length; i++) readLen(new lenClasses[i](i));
%OptimizeFunctionOnNextCall(readArrLenNonEager);
assertEquals(3, readArrLenNonEager(4, 5));
assertOptimized(readArrLenNonEager);

// 2c. Optimizer fold -> unconditional deopt: non-eager producer returns a map
// whose `x` is at a different offset than the homomorphic check.
function makeDiffOffsetNonEager(v, extra) {
  let a = extra + 1;
  let b = extra + 2;
  let c = a - 1;
  let d = b - 2;
  return new DiffOffset(v, d + c - extra);
}
function readDiffOffsetNonEager(v, extra) {
  const o = makeDiffOffsetNonEager(v, extra);
  return readX(o);
}
%PrepareFunctionForOptimization(DiffOffset);
%PrepareFunctionForOptimization(makeDiffOffsetNonEager);
%PrepareFunctionForOptimization(readDiffOffsetNonEager);
for (let i = 0; i < 3; i++) {
  assertEquals(7, readDiffOffsetNonEager(7, 1));
}
%ClearFunctionFeedback(readX);
%PrepareFunctionForOptimization(readX);
for (let i = 0; i < xClasses.length; i++) readX(new xClasses[i](i));
%OptimizeFunctionOnNextCall(readDiffOffsetNonEager);
assertEquals(9, readDiffOffsetNonEager(9, 2));
assertUnoptimized(readDiffOffsetNonEager);

// 3. Direct homomorphic load on Smi deopts cleanly (Turboshaft Smi deopt).
function readHomoDirect(o) {
  return o._origin;
}
%PrepareFunctionForOptimization(readHomoDirect);
for (let i = 0; i < classes.length; i++) {
  readHomoDirect(new classes[i](i, i));
}
%OptimizeFunctionOnNextCall(readHomoDirect);
assertEquals(99, readHomoDirect(new C0(99, 1)));
assertOptimized(readHomoDirect);
assertEquals(undefined, readHomoDirect(7));
assertUnoptimized(readHomoDirect);

// 4. Folded CheckHomomorphicMap must NOT add unnecessary field constness or
// representation dependencies (const Smi mutation and Smi -> Tagged in-place
// generalization must keep optimized code alive).
const depClasses = [];
for (let i = 0; i < 6; i++) {
  depClasses.push(new Function('v', `this.s = v; this.d${i} = ${i};`));
}
const Dep0 = depClasses[0];
const depInst = new Dep0(1);  // const Smi field
function readS(o) {
  return o.s;
}
function makeDep0NonEager(inst, extra) {
  let a = extra + 1;
  let b = extra + 2;
  let c = a - 1;
  let d = b - 2;
  let tag = inst.d0;
  return tag === (d + c - extra) ? inst : inst;
}
function readDepNonEager(inst) {
  const o = makeDep0NonEager(inst, 0);
  return readS(o);
}
%PrepareFunctionForOptimization(readS);
%PrepareFunctionForOptimization(makeDep0NonEager);
%PrepareFunctionForOptimization(readDepNonEager);
for (let i = 0; i < depClasses.length; i++) {
  readS(i === 0 ? depInst : new depClasses[i](i));
}
for (let i = 0; i < 3; i++) {
  assertEquals(1, readDepNonEager(depInst));
}
%OptimizeFunctionOnNextCall(readDepNonEager);
assertEquals(1, readDepNonEager(depInst));
assertOptimized(readDepNonEager);
// Break constness (Smi -> mutable Smi) on another instance.
// Under --stress-maglev, Maglev may eagerly inline makeDep0NonEager into the
// builder's direct PropertyAccessInfo path (which does record constness deps).
const depOther = new Dep0(1);
depOther.s = 2;
assertEquals(1, readDepNonEager(depInst));
assertEquals(2, readDepNonEager(depOther));
if (isTurboFanned(readDepNonEager)) assertOptimized(readDepNonEager);
// Generalize Smi -> Tagged in place.
depOther.s = {boxed: 3};
assertEquals({boxed: 3}, readDepNonEager(depOther));
if (isTurboFanned(readDepNonEager)) assertOptimized(readDepNonEager);

// 5. Polymorphic fresh maps with unmergeable constness (kFastDataConstant vs
// kDataField) at the same offset -> builder TryFoldCheckHomomorphicMap -> Done.
const polyClasses = [];
for (let i = 0; i < 6; i++) {
  polyClasses.push(new Function(
      'v', `this.v = v; this.tag = ${i}; this.extra${i} = ${i};`));
}
const P0 = polyClasses[0];
const P1 = polyClasses[1];
const p0 = new P0(10);      // kFastDataConstant
const p1 = new P1(20);
p1.v = 21;                  // kDataField (mutable)
function readV(o) {
  return o.v;
}
%PrepareFunctionForOptimization(readV);
readV(p0);
readV(p1);
for (let i = 2; i < polyClasses.length; i++) readV(new polyClasses[i](i));

function readPolyFresh(o) {
  let t = o.tag;  // Polymorphic CheckMaps({P0, P1}) installs fresh maps.
  return readV(o) + t;
}
%PrepareFunctionForOptimization(readPolyFresh);
for (let i = 0; i < 3; i++) {
  assertEquals(10, readPolyFresh(p0));
  assertEquals(22, readPolyFresh(p1));
}
%OptimizeFunctionOnNextCall(readPolyFresh);
assertEquals(10, readPolyFresh(p0));
assertEquals(22, readPolyFresh(p1));
assertOptimized(readPolyFresh);

// 6. Smi -> Double map deprecation on a known map.
const smiClasses = [];
for (let i = 0; i < 6; i++) {
  smiClasses.push(new Function('v', `this.a = v; this.p${i} = ${i};`));
}
function readA(o) {
  return o.a;
}
%PrepareFunctionForOptimization(readA);
const smiInstances = smiClasses.map((C, i) => new C(i + 1));
for (const inst of smiInstances) readA(inst);

function readKnownSmi(o) {
  let k = o.p0;
  return readA(o) + k;
}
%PrepareFunctionForOptimization(readKnownSmi);
assertEquals(1, readKnownSmi(smiInstances[0]));
assertEquals(1, readKnownSmi(smiInstances[0]));
%OptimizeFunctionOnNextCall(readKnownSmi);
assertEquals(1, readKnownSmi(smiInstances[0]));
assertOptimized(readKnownSmi);

smiInstances[0].a = 1.5;  // deprecates smiClasses[0]'s map
assertEquals(1.5, readKnownSmi(smiInstances[0]));
assertEquals(2.25, readKnownSmi(new smiClasses[0](2.25)));

// 7. Double homomorphic field + Double -> Tagged in-place generalization
// (both builder direct load and optimizer folded CheckHomomorphicMap).
const dblClasses = [];
for (let i = 0; i < 6; i++) {
  dblClasses.push(new Function('v', `this.d = v; this.q${i} = ${i};`));
}
function readD(o) {
  return o.d;
}
%PrepareFunctionForOptimization(readD);
const dblInstances = dblClasses.map((C, i) => new C(i + 0.5));
for (const inst of dblInstances) readD(inst);

function readKnownDouble(o) {
  let q = o.q0;
  return readD(o) + q;
}
function makeDblNonEager(inst, extra) {
  let a = extra + 1;
  let b = extra + 2;
  let c = a - 1;
  let d = b - 2;
  let q = inst.q1;
  return q === (d + c - extra) ? inst : inst;
}
function readFoldedDouble(inst) {
  const o = makeDblNonEager(inst, 1);
  return readD(o);
}
%PrepareFunctionForOptimization(readKnownDouble);
%PrepareFunctionForOptimization(makeDblNonEager);
%PrepareFunctionForOptimization(readFoldedDouble);
for (let i = 0; i < 3; i++) {
  assertEquals(0.5, readKnownDouble(dblInstances[0]));
  assertEquals(1.5, readFoldedDouble(dblInstances[1]));
}
%OptimizeFunctionOnNextCall(readKnownDouble);
%OptimizeFunctionOnNextCall(readFoldedDouble);
assertEquals(0.5, readKnownDouble(dblInstances[0]));
assertEquals(1.5, readFoldedDouble(dblInstances[1]));
assertOptimized(readKnownDouble);
assertOptimized(readFoldedDouble);
dblInstances[0].d = 'str';
assertEquals('str0', readKnownDouble(dblInstances[0]));
dblInstances[1].d = 'tagged';
assertEquals('tagged', readFoldedDouble(dblInstances[1]));

// 8. Out-of-object property homomorphic load with known map.
const oooClasses = [];
for (let i = 0; i < 6; i++) {
  oooClasses.push(new Function(`this.k${i} = ${i};`));
}
function addMany(o, val) {
  for (let j = 0; j < 20; j++) o['pad' + j] = j;
  o.target = val;
  return o;
}
function readTarget(o) {
  return o.target;
}
%PrepareFunctionForOptimization(readTarget);
const oooInstances = oooClasses.map((C, i) => addMany(new C(), i * 10));
for (const inst of oooInstances) readTarget(inst);

function readKnownOoo(o) {
  let k = o.k0;
  return readTarget(o) + k;
}
%PrepareFunctionForOptimization(readKnownOoo);
assertEquals(0, readKnownOoo(oooInstances[0]));
assertEquals(0, readKnownOoo(oooInstances[0]));
%OptimizeFunctionOnNextCall(readKnownOoo);
assertEquals(0, readKnownOoo(oooInstances[0]));
assertOptimized(readKnownOoo);
oooInstances[0].target = 77;
assertEquals(77, readKnownOoo(oooInstances[0]));
