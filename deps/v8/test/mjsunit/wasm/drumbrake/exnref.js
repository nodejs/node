// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-jitless --drumbrake-exnref --wasm-allow-mixed-eh-for-testing --expose-gc

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestTryTableCatchBranchesToParameterizedLoop() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let loop_sig = builder.addType(
      makeSig([kWasmI32, kWasmExternRef], [kWasmExternRef]));
  let tag = builder.addTag(makeSig([kWasmI32, kWasmExternRef], []));
  builder.addFunction('test', kSig_r_r)
      .addLocals(kWasmI32, 1)
      .addLocals(kWasmExternRef, 1)
      .addBody([
        kExprI32Const, 0,
        kExprLocalGet, 0,
        kExprLoop, loop_sig,
          kExprLocalSet, 2,
          kExprLocalSet, 1,
          kExprLocalGet, 1,
          kExprIf, kWasmVoid,
            kExprLocalGet, 2,
            kExprReturn,
          kExprEnd,
          kExprTryTable, kWasmVoid, 1,
            kCatchNoRef, tag, 0,
            kExprI32Const, 1,
            kExprLocalGet, 2,
            kExprThrow, tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
      ])
      .exportFunc();
  let instance = builder.instantiate();
  let object = {};
  assertSame(object, instance.exports.test(object));
})();

(function TestTryTableSingleReferenceResult() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true)]);
  builder.addFunction('test', kSig_i_v)
      .addBody([
        kExprTryTable, kWasmRef, ...wasmSignedLeb(struct), 0,
          kExprI32Const, 42,
          kGCPrefix, kExprStructNew, struct,
        kExprEnd,
        kGCPrefix, kExprRefCast, ...wasmSignedLeb(struct),
        kGCPrefix, kExprStructGet, struct, 0,
      ])
      .exportFunc();
  assertEquals(42, builder.instantiate().exports.test());
})();

(function TestTryTableCatchOrder() {
  print(arguments.callee.name);
  for (let first of [kCatchNoRef, kCatchRef, kCatchAllNoRef, kCatchAllRef]) {
    for (let second of [kCatchNoRef, kCatchRef, kCatchAllNoRef, kCatchAllRef]) {
      let builder = new WasmModuleBuilder();
      let tag = builder.addTag(kSig_v_v);
      let has_ref = kind => kind == kCatchRef || kind == kCatchAllRef;
      let handler = (kind, depth) =>
          kind == kCatchNoRef || kind == kCatchRef ?
          [kind, tag, depth] : [kind, depth];
      builder.addFunction('test', kSig_i_v)
          .addBody([
            kExprBlock, has_ref(second) ? kExnRefCode : kWasmVoid,
              kExprBlock, has_ref(first) ? kExnRefCode : kWasmVoid,
                kExprTryTable, kWasmVoid, 2,
                  ...handler(first, 0), ...handler(second, 1),
                  kExprThrow, tag,
                kExprEnd,
                kExprUnreachable,
              kExprEnd,
              ...(has_ref(first) ? [kExprDrop] : []),
              kExprI32Const, 1,
              kExprReturn,
            kExprEnd,
            ...(has_ref(second) ? [kExprDrop] : []),
            kExprI32Const, 2,
          ])
          .exportFunc();
      assertEquals(1, builder.instantiate().exports.test());
    }
  }
})();

(function TestTryTableReferencesSurviveGC() {
  print(arguments.callee.name);
  for (let rethrow of [false, true]) {
    let builder = new WasmModuleBuilder();
    let collect = builder.addImport('', 'collect', kSig_v_v);
    let payload = [kWasmI32, kWasmExternRef];
    let tag = builder.addTag(makeSig(payload, []));
    let payload_sig = builder.addType(makeSig([], payload));
    let catch_sig = builder.addType(makeSig([], [...payload, kWasmExnRef]));
    builder.addFunction('test', makeSig([kWasmExternRef], payload))
        .addBody([
          kExprBlock, payload_sig,
            kExprTryTable, kWasmVoid, 1,
              kCatchNoRef, tag, 0,
              kExprBlock, catch_sig,
                kExprTryTable, kWasmVoid, 1,
                  kCatchRef, tag, 0,
                  kExprI32Const, 42,
                  kExprLocalGet, 0,
                  kExprThrow, tag,
                kExprEnd,
                kExprUnreachable,
              kExprEnd,
              ...(rethrow ? [] : [kExprDrop]),
              kExprCallFunction, collect,
              ...(rethrow ? [kExprThrowRef] : [kExprReturn]),
            kExprEnd,
            kExprUnreachable,
          kExprEnd,
          kExprReturn,
        ])
        .exportFunc();
    let instance = builder.instantiate({'': {collect: gc}});
    let object = {rethrow};
    let [number, caught] = instance.exports.test(object);
    assertEquals(42, number);
    assertSame(object, caught);
  }
})();

(function TestJSTagImportSignature() {
  print(arguments.callee.name);
  for (let [params, matches] of [
           [[kWasmExternRef], true],
           [[wasmRefType(kWasmExternRef)], false],
           [[kWasmFuncRef], false],
           [[], false],
           [[kWasmExternRef, kWasmExternRef], false],
       ]) {
    let builder = new WasmModuleBuilder();
    builder.addImportedTag('', 'tag', makeSig(params, []));
    let module = new WebAssembly.Module(builder.toBuffer());
    let instantiate = () =>
        new WebAssembly.Instance(module, {'': {tag: WebAssembly.JSTag}});
    if (matches) {
      instantiate();
    } else {
      assertThrows(instantiate, WebAssembly.LinkError);
    }
  }
})();

(function TestNonJSTagSignatures() {
  print(arguments.callee.name);
  for (let [params, payload] of [
           [[], []],
           [[kWasmI32], [kExprI32Const, 7]],
           [[kWasmExternRef], [kExprRefNull, kExternRefCode]],
           [[kWasmFuncRef], [kExprRefNull, kFuncRefCode]],
           [[kWasmExternRef, kWasmExternRef],
            [kExprRefNull, kExternRefCode, kExprRefNull, kExternRefCode]],
       ]) {
    let builder = new WasmModuleBuilder();
    let throw_js = builder.addImport('', 'throw_js', kSig_v_v);
    let tag = builder.addTag(makeSig(params, []));
    for (let from_js of [false, true]) {
      builder.addFunction(from_js ? 'from_js' : 'from_wasm', kSig_i_v)
          .addBody([
            kExprTry, kWasmI32,
              ...(from_js ? [kExprCallFunction, throw_js] :
                            [...payload, kExprThrow, tag]),
              kExprUnreachable,
            kExprCatch, tag,
              ...params.flatMap(() => [kExprDrop]),
              kExprI32Const, 1,
            kExprCatchAll,
              kExprI32Const, 2,
            kExprEnd,
          ])
          .exportFunc();
    }
    let instance = builder.instantiate({'': {throw_js() { throw {}; }}});
    assertEquals(1, instance.exports.from_wasm());
    assertEquals(2, instance.exports.from_js());
  }
})();

(function TestJSTagRejectsNonNullableExternRefTagAtRuntime() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let throw_js = builder.addImport('', 'throw_js', kSig_v_v);
  let nonnullable_extern_tag =
      builder.addTag(makeSig([wasmRefType(kWasmExternRef)], []));
  builder.addFunction('test', kSig_i_v)
      .addBody([
        kExprTry, kWasmI32,
          kExprCallFunction, throw_js,
          kExprUnreachable,
        kExprCatch, nonnullable_extern_tag,
          kExprDrop,
          kExprI32Const, 1,
        kExprCatchAll,
          kExprI32Const, 2,
        kExprEnd,
      ])
      .exportFunc();
  let instance = builder.instantiate({'': {throw_js() { throw null; }}});
  assertEquals(2, instance.exports.test());
})();

(function TestThrowJSTagAcrossInstancesAndRealms() {
  print(arguments.callee.name);
  let throwing_builder = new WasmModuleBuilder();
  let js_tag = throwing_builder.addImportedTag('', 'tag', kSig_v_r);
  throwing_builder.addFunction('test', kSig_v_r)
      .addBody([
        kExprLocalGet, 0,
        kExprThrow, js_tag,
      ])
      .exportFunc();

  Realm.shared = {module_bytes: throwing_builder.toBuffer()};
  let realm = Realm.create();
  Realm.eval(realm, `
    let module = new WebAssembly.Module(Realm.shared.module_bytes);
    Realm.shared.thrower = new WebAssembly.Instance(module, {
      '': {tag: WebAssembly.JSTag}
    }).exports.test;
  `);

  let calling_builder = new WasmModuleBuilder();
  let thrower = calling_builder.addImport('', 'thrower', kSig_v_r);
  let imported_js_tag = calling_builder.addImportedTag('', 'tag', kSig_v_r);
  calling_builder.addFunction('test', kSig_v_r)
      .addBody([
        kExprLocalGet, 0,
        kExprCallFunction, thrower,
      ])
      .exportFunc();
  calling_builder.addFunction('catch_cross_realm', kSig_i_r)
      .addBody([
        kExprTry, kWasmI32,
          kExprLocalGet, 0,
          kExprCallFunction, thrower,
          kExprUnreachable,
        kExprCatch, imported_js_tag,
          kExprDrop,
          kExprI32Const, 1,
        kExprCatchAll,
          kExprI32Const, 2,
        kExprEnd,
      ])
      .exportFunc();

  let instance = calling_builder.instantiate({'': {
    tag: WebAssembly.JSTag,
    thrower: Realm.shared.thrower,
  }});
  for (let value of [undefined, null, 42, 'exception', {}]) {
    assertThrowsEquals(() => instance.exports.test(value), value);
    assertEquals(1, instance.exports.catch_cross_realm(value));
  }
})();

(function TestCaughtJsNullExnRefBehavesDifferentlyFromWasmNull() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let throw_null = builder.addImport('', 'throw_null', kSig_v_v);
  builder.addFunction('throw_caught_js_null', kSig_v_v)
      .addBody([
        kExprBlock, kExnRefCode,
          kExprTryTable, kWasmVoid, 1,
            kCatchAllRef, 0,
            kExprCallFunction, throw_null,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprRefAsNonNull,
        kExprThrowRef,
      ])
      .exportFunc();
  builder.addFunction('js_null_is_not_wasm_null', kSig_i_v)
      .addBody([
        kExprBlock, kExnRefCode,
          kExprTryTable, kWasmVoid, 1,
            kCatchAllRef, 0,
            kExprCallFunction, throw_null,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprRefIsNull,
      ])
      .exportFunc();
  builder.addFunction('js_null_passes_exnref_ref_test', kSig_i_v)
      .addBody([
        kExprBlock, kExnRefCode,
          kExprTryTable, kWasmVoid, 1,
            kCatchAllRef, 0,
            kExprCallFunction, throw_null,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kGCPrefix, kExprRefTest, kExnRefCode,
      ])
      .exportFunc();
  let repackage_sig =
      builder.addType(makeSig([], [kWasmExnRef, kWasmExnRef]));
  let payload_tag = builder.addTag(makeSig([kWasmExnRef], []));
  builder.addExportOfKind('payload_tag', kExternalTag, payload_tag);
  builder.addFunction('repackage_caught_js_null', kSig_i_v)
      .addLocals(kWasmExnRef, 2)
      .addBody([
        kExprBlock, repackage_sig,
          kExprTryTable, kWasmVoid, 1,
            kCatchRef, payload_tag, 0,
            kExprBlock, kExnRefCode,
              kExprTryTable, kWasmVoid, 1,
                kCatchAllRef, 0,
                kExprCallFunction, throw_null,
              kExprEnd,
              kExprUnreachable,
            kExprEnd,
            kExprThrow, payload_tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 1,
        kExprLocalSet, 0,
        kExprLocalGet, 0,
        kExprRefIsNull,
        kExprI32Eqz,
        kExprLocalGet, 0,
        kGCPrefix, kExprRefTest, kExnRefCode,
        kExprI32And,
      ])
      .exportFunc();
  builder.addFunction('rethrow_repackaged_js_null', kSig_v_v)
      .addBody([
        kExprBlock, repackage_sig,
          kExprTryTable, kWasmVoid, 1,
            kCatchRef, payload_tag, 0,
            kExprBlock, kExnRefCode,
              kExprTryTable, kWasmVoid, 1,
                kCatchAllRef, 0,
                kExprCallFunction, throw_null,
              kExprEnd,
              kExprUnreachable,
            kExprEnd,
            kExprThrow, payload_tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
        kExprThrowRef,
      ])
      .exportFunc();
  builder.addFunction('wasm_null_is_null', kSig_i_v)
      .addBody([
        kExprRefNull, kExnRefCode,
        kExprRefIsNull,
      ])
      .exportFunc();
  builder.addFunction('as_non_null_traps_on_wasm_null', kSig_v_v)
      .addBody([
        kExprRefNull, kExnRefCode,
        kExprRefAsNonNull,
        kExprDrop,
      ])
      .exportFunc();
  builder.addFunction('extern_null_is_null', kSig_i_v)
      .addBody([
        kExprRefNull, kExternRefCode,
        kExprRefIsNull,
      ])
      .exportFunc();
  builder.addFunction('extern_non_null_is_not_null', kSig_i_r)
      .addBody([
        kExprLocalGet, 0,
        kExprRefIsNull,
      ])
      .exportFunc();

  let instance = builder.instantiate({'': {throw_null() { throw null; }}});
  assertEquals(0, instance.exports.js_null_is_not_wasm_null());
  assertEquals(1, instance.exports.js_null_passes_exnref_ref_test());
  assertEquals(1, instance.exports.repackage_caught_js_null());
  assertEquals(1, instance.exports.wasm_null_is_null());
  assertEquals(1, instance.exports.extern_null_is_null());
  assertEquals(0, instance.exports.extern_non_null_is_not_null({}));
  assertThrowsEquals(() => instance.exports.throw_caught_js_null(), null);
  assertThrowsEquals(() => instance.exports.rethrow_repackaged_js_null(), null);
  assertTraps(
      kTrapNullDereference,
      () => instance.exports.as_non_null_traps_on_wasm_null());
})();

(function TestDelegateInsideTryTableCanTargetCaller() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let tag = builder.addTag(kSig_v_v);
  builder.addFunction('test', kSig_v_v)
      .addBody([
        kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, tag, 0,
          kExprTry, kWasmVoid,
            kExprThrow, tag,
          kExprDelegate, 0,
        kExprEnd,
        kExprUnreachable,
      ])
      .exportFunc();
  let instance = builder.instantiate();
  assertThrows(instance.exports.test, WebAssembly.Exception);
})();

(function TestDelegateInsideTryTableSkipsTryTableCatch() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let tag = builder.addTag(kSig_v_v);
  builder.addFunction('test', kSig_i_v)
      .addBody([
        kExprTry, kWasmI32,
          kExprBlock, kWasmVoid,
            kExprTryTable, kWasmVoid, 1,
              kCatchNoRef, tag, 0,
              kExprTry, kWasmVoid,
                kExprThrow, tag,
              kExprDelegate, 0,
            kExprEnd,
            kExprI32Const, 3,
            kExprReturn,
          kExprEnd,
          kExprI32Const, 1,
        kExprCatch, tag,
          kExprI32Const, 2,
        kExprEnd,
      ])
      .exportFunc();
  let instance = builder.instantiate();
  assertEquals(2, instance.exports.test());
})();

(function TestExceptionThrownInsideCatchSkipsItsTry() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let tag_a = builder.addTag(kSig_v_v);
  let tag_b = builder.addTag(kSig_v_v);
  let tag_c = builder.addTag(kSig_v_v);
  builder.addExportOfKind('tag_b', kExternalTag, tag_b);
  builder.addFunction('test', kSig_i_v)
      .addBody([
        kExprTry, kWasmI32,
          kExprThrow, tag_a,
          kExprUnreachable,
        kExprCatch, tag_a,
          kExprTry, kWasmI32,
            kExprThrow, tag_b,
            kExprUnreachable,
          kExprCatch, tag_c,
            kExprI32Const, 1,
          kExprEnd,
        kExprCatch, tag_b,
          kExprI32Const, 2,
        kExprEnd,
      ])
      .exportFunc();
  let instance = builder.instantiate();
  try {
    instance.exports.test();
    assertUnreachable();
  } catch (exception) {
    assertInstanceof(exception, WebAssembly.Exception);
    assertTrue(exception.is(instance.exports.tag_b));
  }
})();
