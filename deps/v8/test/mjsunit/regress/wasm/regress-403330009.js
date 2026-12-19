// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function checkClearsPendingMessage(fn) {
  const iter = {
    [Symbol.iterator]() {
      return this;
    },
    next() {
      return {value: 1, done: false};
    },
    return() {
      fn();
      return {done: true};
    },
  };
  assertThrows(() => new WeakSet(iter), TypeError);
}

// Test try_table catch variants (new exception handling).
(function TestTryTableClearsPendingMessage() {
  const builder = new WasmModuleBuilder();
  const jsTag = builder.addImportedTag('m', 'js_tag', kSig_v_r);
  const tag = builder.addTag(kSig_v_v);
  const externTag = builder.addTag(makeSig([kWasmExternRef], []));
  const jsThrow = builder.addImport('m', 'js_throw', kSig_v_v);

  builder.addFunction('catch_tag', kSig_v_v)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, tag, 0,
            kExprThrow, tag,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_ref_tag', kSig_v_v)
      .addBody([
        kExprBlock, kExnRefCode,
          kExprTryTable, kWasmVoid, 1,
          kCatchRef, tag, 0,
            kExprThrow, tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
      ])
      .exportFunc();

  builder.addFunction('catch_extern_tag', kSig_v_v)
      .addBody([
        kExprBlock, kExternRefCode,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, externTag, 0,
            kExprRefNull, kExternRefCode,
            kExprThrow, externTag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
      ])
      .exportFunc();

  builder.addFunction('catch_js_tag', kSig_v_v)
      .addBody([
        kExprBlock, kExternRefCode,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, jsTag, 0,
            kExprCallFunction, jsThrow,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
      ])
      .exportFunc();

  builder.addFunction('catch_all_wasm', kSig_v_v)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
          kCatchAllNoRef, 0,
            kExprThrow, tag,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_all_js', kSig_v_v)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
          kCatchAllNoRef, 0,
            kExprCallFunction, jsThrow,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_all_ref', kSig_v_v)
      .addBody([
        kExprBlock, kExnRefCode,
          kExprTryTable, kWasmVoid, 1,
          kCatchAllRef, 0,
            kExprThrow, tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
      ])
      .exportFunc();

  builder.addFunction('unmatched_then_outer_catch', kSig_v_v)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, tag, 0,
            kExprBlock, kExternRefCode,
              kExprTryTable, kWasmVoid, 1,
              kCatchNoRef, externTag, 0,
                kExprThrow, tag,
              kExprEnd,
              kExprUnreachable,
            kExprEnd,
            kExprDrop,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_ref_and_throw_ref_recatch', kSig_v_v)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, tag, 0,
            kExprBlock, kExnRefCode,
              kExprTryTable, kWasmVoid, 1,
              kCatchRef, tag, 0,
                kExprThrow, tag,
              kExprEnd,
              kExprUnreachable,
            kExprEnd,
            kExprThrowRef,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  const instance = builder.instantiate({
    m: {
      js_tag: WebAssembly.JSTag,
      js_throw() {
        throw new Error('boom');
      },
    },
  });

  checkClearsPendingMessage(instance.exports.catch_tag);
  checkClearsPendingMessage(instance.exports.catch_ref_tag);
  checkClearsPendingMessage(instance.exports.catch_extern_tag);
  checkClearsPendingMessage(instance.exports.catch_js_tag);
  checkClearsPendingMessage(instance.exports.catch_all_wasm);
  checkClearsPendingMessage(instance.exports.catch_all_js);
  checkClearsPendingMessage(instance.exports.catch_all_ref);
  checkClearsPendingMessage(instance.exports.unmatched_then_outer_catch);
  checkClearsPendingMessage(instance.exports.catch_ref_and_throw_ref_recatch);
})();

// Test legacy try/catch/catch_all variants.
(function TestLegacyTryCatchClearsPendingMessage() {
  const builder = new WasmModuleBuilder();
  const jsTag = builder.addImportedTag('m', 'js_tag', kSig_v_r);
  const tag = builder.addTag(kSig_v_v);
  const externTag = builder.addTag(makeSig([kWasmExternRef], []));
  const jsThrow = builder.addImport('m', 'js_throw', kSig_v_v);

  builder.addFunction('catch_tag', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprThrow, tag,
        kExprCatch, tag,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_extern_tag', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprRefNull, kExternRefCode,
          kExprThrow, externTag,
        kExprCatch, externTag,
          kExprDrop,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_js_tag', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprCallFunction, jsThrow,
        kExprCatch, jsTag,
          kExprDrop,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_all_wasm', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprThrow, tag,
        kExprCatchAll,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('catch_all_js', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprCallFunction, jsThrow,
        kExprCatchAll,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('delegate_to_outer_catch', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprTry, kWasmVoid,
            kExprThrow, tag,
          kExprDelegate, 0,
        kExprCatch, tag,
        kExprEnd,
      ])
      .exportFunc();

  builder.addFunction('rethrow_and_recatch', kSig_v_v)
      .addBody([
        kExprTry, kWasmVoid,
          kExprTry, kWasmVoid,
            kExprThrow, tag,
          kExprCatch, tag,
            kExprRethrow, 0,
          kExprEnd,
        kExprCatch, tag,
        kExprEnd,
      ])
      .exportFunc();

  const instance = builder.instantiate({
    m: {
      js_tag: WebAssembly.JSTag,
      js_throw() {
        throw new Error('boom');
      },
    },
  });

  checkClearsPendingMessage(instance.exports.catch_tag);
  checkClearsPendingMessage(instance.exports.catch_extern_tag);
  checkClearsPendingMessage(instance.exports.catch_js_tag);
  checkClearsPendingMessage(instance.exports.catch_all_wasm);
  checkClearsPendingMessage(instance.exports.catch_all_js);
  checkClearsPendingMessage(instance.exports.delegate_to_outer_catch);
  checkClearsPendingMessage(instance.exports.rethrow_and_recatch);
})();
