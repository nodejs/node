// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --wasm-js-interop --no-wasm-lazy-compilation

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Verifies that Liftoff produces the same frame size during initial eager
// compilation (when well_known_imports is still kUninstantiated) and during
// deopt recompilation (after instantiation updates well_known_imports to
// kGeneric). Previously, PrototypeSetupSequenceDetector inspected mutable
// well_known_imports, emitting the fast-path merge only on the first compile
// and changing register allocation / frame size on deopt.
function runTest(importModule, importName, instantiateOptions) {
  const builder = new WasmModuleBuilder();

  const $arrayExtern = builder.addArray(kWasmExternRef, {final: true});
  const $arrayFunc = builder.addArray(kWasmFuncRef, {final: true});
  const $arrayI8 = builder.addArray(kWasmI8, {final: true});
  const $configureAllSig = builder.addType(makeSig(
      [
        wasmRefNullType($arrayExtern), wasmRefNullType($arrayFunc),
        wasmRefNullType($arrayI8), kWasmExternRef
      ],
      []));
  const $calleeSig = builder.addType(kSig_i_v);
  const $mainSig = builder.addType(
      makeSig([wasmRefType($calleeSig), kWasmExternRef, kWasmI32, kWasmI32],
              [kWasmI32]));

  const $configureAll =
      builder.addImport(importModule, importName, $configureAllSig);
  const $constructors =
      builder.addImportedGlobal('c', 'constructors', kWasmExternRef, false);

  const $table = builder.addTable(kWasmExternRef, 1, 1);
  const $globalI32 = builder.addGlobal(kWasmI32, true, false);

  builder.addFunction('callee1', $calleeSig)
      .addBody([kExprI32Const, 1])
      .exportFunc();
  builder.addFunction('callee2', $calleeSig)
      .addBody([kExprI32Const, 2])
      .exportFunc();

  const $elemExtern = builder.addPassiveElementSegment([], kWasmExternRef);
  const $elemFunc = builder.addPassiveElementSegment([], kWasmFuncRef);
  const $dataSeg = builder.addPassiveDataSegment([]);

  const kStackConsts = 100;
  const body = [
    kExprLocalGet, 2,
    kExprIf, kWasmVoid,
      // Prototype setup pattern recognized by PrototypeSetupSequenceDetector.
      kExprI32Const, 0, kExprI32Const, 0,
      kGCPrefix, kExprArrayNewElem, $arrayExtern, $elemExtern,
      kExprI32Const, 0, kExprI32Const, 0,
      kGCPrefix, kExprArrayNewElem, $arrayFunc, $elemFunc,
      kExprI32Const, 0, kExprI32Const, 0,
      kGCPrefix, kExprArrayNewData, $arrayI8, $dataSeg,
      kExprGlobalGet, $constructors,
      kExprCallFunction, $configureAll,
  ];
  for (let i = 0; i < kStackConsts; i++) {
    body.push(kExprI64Const, 0);
  }
  body.push(
      // Register allocation here depends on whether the prototype setup fast
      // path materialized the uninitialized local into a register. A register
      // swap cycle in PrepareBuiltinCall for table.set spills at TopSpillOffset
      // above the kStackConsts constants, inflating the Liftoff frame size.
      kExprGlobalGet, $globalI32.index,
      kExprGlobalGet, $globalI32.index,
      kExprLocalSet, 3,
      kExprLocalGet, 1,
      kExprTableSet, $table.index,
  );
  for (let i = 0; i < kStackConsts; i++) {
    body.push(kExprDrop);
  }
  body.push(
    kExprEnd,
    kExprLocalGet, 0,
    kExprCallRef, $calleeSig,
  );

  builder.addFunction('main', $mainSig)
      .addLocals(kWasmI32, 1)
      .addBody(body)
      .exportFunc();

  let calls = 0;
  const imports = {
    c: {constructors: {}},
    [importModule]: {
      [importName]: () => {
        calls++;
      }
    },
  };
  const instance = builder.instantiate(imports, instantiateOptions);
  const {main, callee1, callee2} = instance.exports;

  assertEquals(1, main(callee1, null, 1, 0));
  assertEquals(1, calls);
  %WasmTierUpFunction(main);
  // Changing the call_ref target triggers an eager deopt and Liftoff recompile.
  assertEquals(2, main(callee2, null, 1, 0));
  assertEquals(2, calls);
}

// 1. Module compiled without {builtins: ['js-prototypes']}.
runTest('wasm:js-prototypes', 'configureAll', undefined);

// 2. Module compiled with {builtins: ['js-prototypes']}, calling a non-builtin
//    user import that shares configureAll's signature.
runTest('user', 'configureAll', {builtins: ['js-prototypes']});
