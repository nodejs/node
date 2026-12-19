// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --no-liftoff --no-wasm-lazy-compilation

// Regression test for crbug.com/593234878: O(N) UnhandledLiveRangeQueue::erase
// during Turboshaft linear scan register allocation.
//
// Keeps `kLiveValues` i32 locals live across `kAlternations` alternating
// 3-predecessor spill/reload blocks with their final register uses placed after
// a long arithmetic tail of `kTailOps` operations. Originally each spill block
// split every active range at its far-future use and inserted a recombinable
// tail into `unhandled_live_ranges()`, and each reload block erased and
// recombined it; kept as a stress test for alternating spill/reload chains.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const kLiveValues = 8;
const kAlternations = 80;
const kTailOps = 2000;

function buildModuleBytes() {
  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 1);
  builder.exportMemoryAs('memory');
  const noop = builder.addImport('env', 'noop', kSig_v_v);

  // Params: $selector (0), $target (1), $base (2).
  // Locals: v0..v_{kLiveValues-1} (3..3+kLiveValues-1), $acc (3+kLiveValues).
  const accLocal = 3 + kLiveValues;
  const body = [];

  for (let r = 0; r < kLiveValues; r++) {
    body.push(
      kExprLocalGet, 2,
      kExprI32LoadMem, 2, r * 4,
      kExprLocalSet, 3 + r,
    );
  }

  const totalBlocks = kAlternations * 2;
  let storeVal = 1;
  for (let i = 0; i < totalBlocks; i++) {
    body.push(kExprBlock, kWasmVoid);
  }

  // Two predecessors that call `noop` (spilling all live values) and branch via
  // br_table to every even block so majority vote spills there. The `$target <
  // 10000` guard keeps a fallthrough edge into the register-use block below so
  // the call-spills only split up to those uses rather than across the chain.
  for (let s = 0; s < 2; s++) {
    body.push(
      kExprLocalGet, 0, kExprI32Const, s, kExprI32Eq,
      kExprIf, kWasmVoid,
        kExprCallFunction, ...wasmUnsignedLeb(noop),
        kExprI32Const, 0, kExprI32Const, storeVal++ & 0x3f,
        kExprI32StoreMem, 2, 0,
        kExprLocalGet, 1, ...wasmI32Const(10000), kExprI32LtU,
        kExprIf, kWasmVoid,
          kExprLocalGet, 1, kExprBrTable, ...wasmUnsignedLeb(kAlternations),
    );
    for (let p = 0; p < kAlternations; p++) {
      body.push(...wasmUnsignedLeb(2 + 2 * p));
    }
    body.push(...wasmUnsignedLeb(2), kExprEnd, kExprEnd);
  }

  // Register uses so the call-spills above split only up to here, leaving the
  // values active in registers entering the active predecessors below.
  for (let r = 0; r < kLiveValues; r++) {
    body.push(
      kExprLocalGet, accLocal,
      kExprLocalGet, 3 + r,
      kExprI32LoadMem, 2, 0,
      kExprI32Add,
      kExprLocalSet, accLocal,
    );
  }

  // Two predecessors keeping all live values in registers and branching to
  // every odd block so majority vote reloads there.
  for (let a = 0; a < 2; a++) {
    body.push(
      kExprLocalGet, 0, kExprI32Const, 2 + a, kExprI32Eq,
      kExprIf, kWasmVoid,
        kExprI32Const, 0, kExprI32Const, storeVal++ & 0x3f,
        kExprI32StoreMem, 2, 0,
        kExprLocalGet, 1, kExprBrTable, ...wasmUnsignedLeb(kAlternations),
    );
    for (let p = 0; p < kAlternations; p++) {
      body.push(...wasmUnsignedLeb(1 + (2 * p + 1)));
    }
    body.push(...wasmUnsignedLeb(2), kExprEnd);
  }

  // Alternating spill/reload fallthrough chain.
  for (let k = 0; k < totalBlocks; k++) {
    body.push(
      kExprEnd,
      kExprI32Const, 4, kExprI32Const, storeVal++ & 0x3f,
      kExprI32StoreMem, 2, 0,
    );
  }

  // Long tail placing the final uses after thousands of unhandled live ranges.
  for (let i = 0; i < kTailOps; i++) {
    body.push(
      kExprLocalGet, accLocal,
      kExprI32Const, 3,
      kExprI32Mul,
      kExprI32Const, 1,
      kExprI32Xor,
      kExprLocalSet, accLocal,
    );
  }

  // Far-future register uses of v0..v_{kLiveValues-1}.
  for (let r = 0; r < kLiveValues; r++) {
    body.push(
      kExprLocalGet, accLocal,
      kExprLocalGet, 3 + r,
      kExprI32LoadMem, 2, 0,
      kExprI32Add,
      kExprLocalSet, accLocal,
    );
  }

  body.push(kExprLocalGet, accLocal);

  builder.addFunction('main',
                      makeSig([kWasmI32, kWasmI32, kWasmI32], [kWasmI32]))
    .addLocals(kWasmI32, kLiveValues + 1)
    .addBody(body)
    .exportFunc();

  return builder.toBuffer();
}

const module = new WebAssembly.Module(buildModuleBytes());
const instance = new WebAssembly.Instance(module, {env: {noop: () => {}}});

// Store distinct in-bounds addresses (bytes 64..92) at base=32 and distinct
// payloads (10..80) at those addresses (untouched by the stores to 0 and 4).
const mem = new DataView(instance.exports.memory.buffer);
let sum = 0;
for (let r = 0; r < kLiveValues; r++) {
  mem.setInt32((8 + r) * 4, (16 + r) * 4, true);
  mem.setInt32((16 + r) * 4, (r + 1) * 10, true);
  sum += (r + 1) * 10;
}

function expectedFor(initialAcc) {
  let acc = initialAcc;
  for (let i = 0; i < kTailOps; i++) {
    acc = (Math.imul(acc, 3) ^ 1) | 0;
  }
  return (acc + sum) | 0;
}

// Selector 0 jumps from a spill predecessor to the chain (skipping the first
// use sum); selectors 2 and 4 run through the first use sum before the chain.
assertEquals(expectedFor(0), instance.exports.main(0, 0, 32));
assertEquals(expectedFor(sum), instance.exports.main(2, 0, 32));
assertEquals(expectedFor(sum), instance.exports.main(4, 0, 32));
