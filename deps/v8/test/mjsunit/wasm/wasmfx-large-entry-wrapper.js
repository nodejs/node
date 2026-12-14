// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --wasm-growable-stacks --expose-gc

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestLargeEntryWrapperDoesNotCorruptAdjacentStacks() {
  const kNumParams = 100;    // 100 v128 parameters (1,600 bytes)
  const kNumReturns = 1000;  // 1000 v128 returns (~32 KB in entry wrapper)
  const kNumVictims = 32;

  const builder = new WasmModuleBuilder();
  const sig_v_v = builder.addType(kSig_v_v);
  const cont_v_v = builder.addCont(sig_v_v);
  const sig_block = builder.addType(makeSig([], [wasmRefType(cont_v_v)]));
  const sig_big = builder.addType(makeSig(
      new Array(kNumParams).fill(kWasmS128),
      new Array(kNumReturns).fill(kWasmS128)));
  const cont_big = builder.addCont(sig_big);
  const sig_v_i = builder.addType(kSig_v_i);

  const boom_import = builder.addImport('m', 'boom', sig_v_v);
  const victims =
      builder.addTable(wasmRefNullType(cont_v_v), kNumVictims, kNumVictims);
  const tag0 = builder.addTag(kSig_v_v);
  const g_big = builder.addGlobal(wasmRefNullType(cont_big), true, false);

  const victim_fn = builder.addFunction('victim_fn', sig_v_v)
                        .addLocals(kWasmExternRef, 16)
                        .addBody([
                          kExprSuspend, tag0,
                        ]);

  // Also call a function with a large frame inside the big continuation to
  // verify growable stack segment growth/shrinking works on top of the
  // oversized initial segment.
  const grow_helper = builder.addFunction('grow_helper', sig_v_v)
                          .addLocals(kWasmI64, 600)
                          .addBody([
                            kExprCallFunction, boom_import,
                          ]);

  const big_body = [kExprCallFunction, grow_helper.index];
  for (let i = 0; i < kNumReturns; i++) {
    big_body.push(kExprLocalGet, 0);
  }
  const big_fn = builder.addFunction('big_fn', sig_big).addBody(big_body);

  builder.addFunction('alloc_big', sig_v_v)
      .addBody([
        kExprRefFunc, big_fn.index,
        kExprContNew, cont_big,
        kExprGlobalSet, g_big.index,
      ])
      .exportFunc();

  builder.addFunction('alloc_and_suspend_victim', sig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprBlock, sig_block,
          kExprRefFunc, victim_fn.index,
          kExprContNew, cont_v_v,
          kExprResume, cont_v_v, 1, kOnSuspend, tag0, 0,
          kExprUnreachable,
        kExprEnd,
        kExprTableSet, victims.index,
      ])
      .exportFunc();

  const resume_big_body = [];
  for (let i = 0; i < kNumParams; i++) {
    resume_big_body.push(...wasmS128Const(new Array(16).fill(0x41)));
  }
  resume_big_body.push(
      kExprGlobalGet, g_big.index,
      kExprResume, cont_big, 0);
  for (let i = 0; i < kNumReturns; i++) {
    resume_big_body.push(kExprDrop);
  }
  builder.addFunction('resume_big', sig_v_v)
      .addBody(resume_big_body)
      .exportFunc();

  builder.addFunction('resume_victim', sig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprTableGet, victims.index,
        kExprResume, cont_v_v, 0,
      ])
      .exportFunc();

  builder.addDeclarativeElementSegment([victim_fn.index, big_fn.index]);

  let boom_called = false;
  let instance;
  instance = builder.instantiate({
    m: {
      boom() {
        boom_called = true;
        gc();
        for (let i = 0; i < kNumVictims; i++) {
          instance.exports.resume_victim(i);
        }
      },
    },
  });

  // Prime the stack pool with a small retired continuation first so alloc_big
  // exercises StackPool::GetOrAllocate with an undersized pooled stack.
  instance.exports.alloc_and_suspend_victim(0);
  instance.exports.resume_victim(0);

  for (let i = 0; i < 16; i++) {
    instance.exports.alloc_and_suspend_victim(i);
  }
  instance.exports.alloc_big();
  for (let i = 16; i < kNumVictims; i++) {
    instance.exports.alloc_and_suspend_victim(i);
  }

  instance.exports.resume_big();
  assertTrue(boom_called);
})();
