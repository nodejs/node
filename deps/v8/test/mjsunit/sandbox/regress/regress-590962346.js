// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax --lazy

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const kHeapObjectTag = 1;
const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const read32 = addr => memory.getUint32(addr >>> 0, true);
const write32 = (addr, val) => memory.setUint32(addr >>> 0, val >>> 0, true);
const tagged = obj => (Sandbox.getAddressOf(obj) + kHeapObjectTag) >>> 0;

// Module A caches dispatch_table[0] across a caught
// DataView.prototype.byteLength TypeError, then writes global #5 (aliasing
// dispatch_table[0].target's offset) before a second call_indirect on table[0].
const builderA = new WasmModuleBuilder();
const sig_i_v = builderA.addType(kSig_i_v);
const sig_d_r = builderA.addType(makeSig([kWasmExternRef], [kWasmF64]));
const sig_i_ir =
    builderA.addType(makeSig([kWasmI32, kWasmExternRef], [kWasmI32]));
const tableImport = builderA.addImportedTable('m', 'functions', 1, 1);
const dvByteLenImport = builderA.addImport('m', 'dvByteLen', sig_d_r);
builderA.addGlobal(kWasmI32, true, false, wasmI32Const(700000));
for (let i = 0; i < 4; ++i) builderA.addGlobal(kWasmI32, true, false);
const global5 = builderA.addGlobal(kWasmI32, true, false);

builderA.addFunction('driver', sig_i_ir)
    .addBody([
      kExprI32Const, 0,
      kExprCallIndirect, sig_i_v, tableImport,
      kExprDrop,
      kExprLocalGet, 0,
      kExprIf, kWasmVoid,
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1, kCatchAllNoRef, 0,
            kExprLocalGet, 1,
            kExprCallFunction, dvByteLenImport,
            kExprDrop,
            kExprI32Const, 0,
            kExprReturn,
          kExprEnd,
        kExprEnd,
        kExprI32Const, 0,
        kExprGlobalSet, global5.index,
        kExprI32Const, 0,
        kExprCallIndirect, sig_i_v, tableImport,
        kExprReturn,
      kExprEnd,
      kExprI32Const, 0,
    ])
    .exportFunc();

builderA.addFunction('seed', sig_i_v).addBody([kExprI32Const, 7]).exportFunc();

// Module D declares 4 functions so `target` (defined index 3) is out of bounds
// for Module A's 2-entry tiering_budget_array.
const builderD = new WasmModuleBuilder();
const d_sig_i_v = builderD.addType(kSig_i_v);
const dGlobal0 = builderD.addGlobal(kWasmI32, true, false, wasmI32Const(1));
for (let i = 0; i < 3; ++i) {
  builderD.addFunction(`pad${i}`, d_sig_i_v).addBody([kExprI32Const, i]);
}
builderD.addFunction('target', d_sig_i_v)
    .addLocals(kWasmI32, 1)
    .addBody([
      kExprGlobalGet, dGlobal0.index,
      kExprLocalSet, 0,
      kExprLoop, kWasmVoid,
        ...new Array(142).fill(kExprNop),
        kExprLocalGet, 0,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
      ...wasmI32Const(222),
    ])
    .exportFunc();

const table =
    new WebAssembly.Table({element: 'anyfunc', initial: 1, maximum: 1});
const dvByteLen = Function.prototype.call.bind(
    Object.getOwnPropertyDescriptor(DataView.prototype, 'byteLength').get);
const d = builderD.instantiate();
const a = builderA.instantiate({m: {functions: table, dvByteLen}});
assertEquals(222, d.exports.target());

table.set(0, a.exports.seed);
for (let i = 0; i < 30; ++i) a.exports.driver(0, null);
%WasmTierUpFunction(a.exports.driver);
a.exports.driver(0, null);

const errStr = '<error>';
const errStrAddr = Sandbox.getAddressOf(errStr);
const origErrStrMap = read32(errStrAddr);

const origTypeErrorInitialMap = read32(Sandbox.getAddressOf(new TypeError()));
const typeErrorAddr = Sandbox.getAddressOf(TypeError);
let typeErrorSlot = -1;
for (let off = 0; off < Sandbox.getSizeOf(TypeError); off += 4) {
  if (read32(typeErrorAddr + off) === origTypeErrorInitialMap) {
    typeErrorSlot = typeErrorAddr + off;
    break;
  }
}
const typeErrorProtoTagged = tagged(TypeError.prototype);

// Short chain of compiled JSFunctions so CalculateExpectedNofProperties spends
// enough cycles after compiling `lazyFn` for the worker to swap `<error>`'s
// map.
let chainHead = Error;
for (let i = 0; i < 80; ++i) {
  const fn = function() {};
  fn();
  Object.setPrototypeOf(fn, chainHead);
  chainHead = fn;
}

const lazyFns = [
  function() { return 0; },
  function() { return 1; },
  function() { return 2; },
  function() { return 3; },
  function() { return 4; },
  function() { return 5; },
  function() { return 6; },
  function() { return 7; },
];
for (const fn of lazyFns) {
  Object.setPrototypeOf(fn, chainHead);
}

const kSfiOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE'), 'shared_function_info');
const kTrustedDataOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('SHARED_FUNCTION_INFO_TYPE'),
    'trusted_function_data');
const kStringLengthOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('CONS_ONE_BYTE_STRING_TYPE'), 'length');

let toStringHits = 0;
const donor = Object.create({
  toString() {
    write32(errStrAddr, origErrStrMap);
    write32(typeErrorSlot, origTypeErrorInitialMap);
    ++toStringHits;
    table.set(0, d.exports.target);
    return 'ok';
  }
});
const donorMap = read32(Sandbox.getAddressOf(donor));

// ctrl: [0] = state (0: init, 1: armed, 2: watching, 3: done, -1: stop),
//       [1] = sfiSlot, [2] = initSfiVal, [3] = mapToWrite.
const sab = new SharedArrayBuffer(16);
const ctrl = new Int32Array(sab);

function workerMain() {
  onmessage = function({data: {sab, errStrAddr}}) {
    const ctrl = new Int32Array(sab);
    const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
    Atomics.store(ctrl, 0, 3);
    while (Atomics.load(ctrl, 0) !== -1) {
      if (Atomics.load(ctrl, 0) === 1) {
        const sfiSlot = Atomics.load(ctrl, 1) >>> 0;
        const initSfiVal = Atomics.load(ctrl, 2) >>> 0;
        const writeMap = Atomics.load(ctrl, 3) >>> 0;
        Atomics.store(ctrl, 0, 2);
        while ((memory.getUint32(sfiSlot, true) >>> 0) === initSfiVal &&
               Atomics.load(ctrl, 0) !== -1) {}
        memory.setUint32(errStrAddr, writeMap, true);
        Atomics.store(ctrl, 0, 3);
      }
    }
  };
}

const worker = new Worker(workerMain, {type: 'function'});
worker.postMessage({sab, errStrAddr});
while (Atomics.load(ctrl, 0) !== 3) {}

for (let w = 0; w < 10; ++w) {
  Atomics.store(ctrl, 1, errStrAddr);
  Atomics.store(ctrl, 2, origErrStrMap ^ 1);
  Atomics.store(ctrl, 3, origErrStrMap);
  Atomics.store(ctrl, 0, 1);
  while (Atomics.load(ctrl, 0) !== 3) {}
}

const part = 'a'.repeat(20);
const bigStr = part + part;
write32(Sandbox.getAddressOf(bigStr) + kStringLengthOffset, 0x1ffffff0);

for (let i = 0; i < lazyFns.length && toStringHits === 0; ++i) {
  const lazyFn = lazyFns[i];
  const sfiSlot =
      (read32(Sandbox.getAddressOf(lazyFn) + kSfiOffset) & ~1) +
      kTrustedDataOffset;
  const initSfiVal = read32(sfiSlot);
  Object.setPrototypeOf(TypeError, lazyFn);
  table.set(0, a.exports.seed);
  write32(errStrAddr, origErrStrMap);
  write32(typeErrorSlot, typeErrorProtoTagged);

  Atomics.store(ctrl, 1, sfiSlot);
  Atomics.store(ctrl, 2, initSfiVal);
  Atomics.store(ctrl, 3, donorMap);
  Atomics.store(ctrl, 0, 1);
  while (Atomics.load(ctrl, 0) !== 2) {}

  a.exports.driver(1, bigStr);

  while (Atomics.load(ctrl, 0) !== 3) {}
  write32(errStrAddr, origErrStrMap);
}

Atomics.store(ctrl, 0, -1);
worker.terminate();
assertEquals(0, toStringHits);
