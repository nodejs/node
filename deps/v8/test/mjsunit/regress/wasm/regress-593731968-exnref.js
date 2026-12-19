// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const realm = Realm.create();
const otherJSTag = Realm.eval(realm, 'WebAssembly.JSTag');

(function TestThrowCrossRealmJSTag() {
  const builder = new WasmModuleBuilder();
  const js_tag = builder.addImportedTag('', 'tag', kSig_v_r);
  builder.addFunction('throw_val', kSig_v_r)
      .addBody([
        kExprLocalGet, 0,
        kExprThrow, js_tag,
      ])
      .exportFunc();

  const instance = builder.instantiate({'': {tag: otherJSTag}});
  const obj = {};

  assertThrowsEquals(() => instance.exports.throw_val(obj), obj);
  assertThrowsEquals(() => instance.exports.throw_val(42), 42);
  assertThrowsEquals(() => instance.exports.throw_val(null), null);
  assertThrowsEquals(() => instance.exports.throw_val(undefined), undefined);
})();

(function TestCatchTryTableCrossRealmJSTag() {
  const builder = new WasmModuleBuilder();
  const js_tag = builder.addImportedTag('', 'tag', kSig_v_r);
  function throw_ref(x) {
    throw x;
  }
  const kJSThrowRef = builder.addImport('', 'throw_ref', kSig_r_r);
  const try_sig_index = builder.addType(kSig_r_v);
  const catch_ref_sig_index =
      builder.addType(makeSig([], [kWasmExternRef, kWasmExnRef]));
  const caught = builder.addGlobal(kWasmI32, true, false).exportAs('caught');

  builder.addFunction('catch_no_ref', kSig_r_r)
      .addBody([
        kExprBlock, try_sig_index,
          kExprTryTable, try_sig_index, 1,
            kCatchNoRef, js_tag, 0,
            kExprLocalGet, 0,
            kExprCallFunction, kJSThrowRef,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_ref', kSig_r_r)
      .addBody([
        kExprBlock, catch_ref_sig_index,
          kExprTryTable, try_sig_index, 1,
            kCatchRef, js_tag, 0,
            kExprLocalGet, 0,
            kExprCallFunction, kJSThrowRef,
          kExprEnd,
          kExprReturn,
        kExprEnd,
        kExprDrop,
      ])
      .exportFunc();

  builder.addFunction('catch_ref_and_throw_ref', kSig_r_r)
      .addBody([
        kExprBlock, catch_ref_sig_index,
          kExprTryTable, try_sig_index, 1,
            kCatchRef, js_tag, 0,
            kExprLocalGet, 0,
            kExprCallFunction, kJSThrowRef,
          kExprEnd,
          kExprReturn,
        kExprEnd,
        kExprI32Const, 1,
        kExprGlobalSet, caught.index,
        kExprThrowRef,
      ])
      .exportFunc();

  const instance =
      builder.instantiate({'': {throw_ref: throw_ref, tag: otherJSTag}});
  const obj = {};
  const not_js_tag = new WebAssembly.Tag({parameters: ['externref']});
  const exn = new WebAssembly.Exception(not_js_tag, [obj]);

  assertSame(obj, instance.exports.catch_no_ref(obj));
  assertSame(42, instance.exports.catch_no_ref(42));
  assertSame(obj, instance.exports.catch_ref(obj));
  assertSame(42, instance.exports.catch_ref(42));

  instance.exports.caught.value = 0;
  assertThrowsEquals(() => instance.exports.catch_ref_and_throw_ref(obj), obj);
  assertEquals(1, instance.exports.caught.value);

  assertThrowsEquals(() => instance.exports.catch_no_ref(exn), exn);
  assertThrowsEquals(() => instance.exports.catch_ref(exn), exn);

  instance.exports.caught.value = 0;
  assertThrowsEquals(() => instance.exports.catch_ref_and_throw_ref(exn), exn);
  assertEquals(0, instance.exports.caught.value);
})();

(function TestCrossInstanceCrossRealmJSTag() {
  const throwBuilder = new WasmModuleBuilder();
  const throwTag = throwBuilder.addImportedTag('', 'tag', kSig_v_r);
  throwBuilder.addFunction('throw_val', kSig_v_r)
      .addBody([kExprLocalGet, 0, kExprThrow, throwTag])
      .exportFunc();
  const throwInst = throwBuilder.instantiate({'': {tag: otherJSTag}});

  const catchBuilder = new WasmModuleBuilder();
  const catchTag = catchBuilder.addImportedTag('', 'tag', kSig_v_r);
  const importedThrow = catchBuilder.addImport('', 'throw_val', kSig_v_r);
  const trySig = catchBuilder.addType(kSig_r_v);
  catchBuilder.addFunction('call_and_catch', kSig_r_r)
      .addBody([
        kExprBlock, trySig,
          kExprTryTable, trySig, 1,
            kCatchNoRef, catchTag, 0,
            kExprLocalGet, 0,
            kExprCallFunction, importedThrow,
            kExprUnreachable,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  const catchInst = catchBuilder.instantiate({
    '': {tag: WebAssembly.JSTag, throw_val: throwInst.exports.throw_val},
  });
  const obj = {};
  assertSame(obj, catchInst.exports.call_and_catch(obj));
})();
