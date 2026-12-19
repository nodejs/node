// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const realm = Realm.create();
const otherJSTag = Realm.eval(realm, 'WebAssembly.JSTag');
const otherTagCtor = Realm.eval(realm, 'WebAssembly.Tag');
const otherTypeError = Realm.eval(realm, 'TypeError');

// Each realm keeps its own WebAssembly.Tag wrapper with its own prototype,
// while sharing the underlying JS exception tag identity.
assertNotSame(WebAssembly.JSTag, otherJSTag);
assertTrue(WebAssembly.JSTag instanceof WebAssembly.Tag);
assertTrue(otherJSTag instanceof otherTagCtor);
assertFalse(otherJSTag instanceof WebAssembly.Tag);

(function TestExceptionConstructorCrossRealmJSTag() {
  const obj = {};
  assertThrows(() => new WebAssembly.Exception(otherJSTag, [obj]), TypeError);

  const makeOtherExn =
      Realm.eval(realm, '(tag, val) => new WebAssembly.Exception(tag, [val])');
  assertThrows(() => makeOtherExn(WebAssembly.JSTag, obj), otherTypeError);

  // Re-exporting another realm's JSTag must still be rejected.
  const builder = new WasmModuleBuilder();
  const js_tag = builder.addImportedTag('', 'tag', kSig_v_r);
  builder.addExportOfKind('tag', kExternalTag, js_tag);
  const instance = builder.instantiate({'': {tag: otherJSTag}});
  assertThrows(
      () => new WebAssembly.Exception(instance.exports.tag, [obj]), TypeError);
})();

(function TestCatchLegacyTryCrossRealmJSTag() {
  const builder = new WasmModuleBuilder();
  const js_tag = builder.addImportedTag('', 'tag', kSig_v_r);
  function throw_ref(x) {
    throw x;
  }
  const kJSThrowRef = builder.addImport('', 'throw_ref', kSig_r_r);
  const try_sig_index = builder.addType(kSig_r_v);

  builder.addFunction('catch_legacy', kSig_r_r)
      .addBody([
        kExprTry, try_sig_index,
          kExprLocalGet, 0,
          kExprCallFunction, kJSThrowRef,
        kExprCatch, js_tag,
        kExprEnd,
      ])
      .exportFunc();

  const instance =
      builder.instantiate({'': {throw_ref: throw_ref, tag: otherJSTag}});
  const obj = {};
  const not_js_tag = new WebAssembly.Tag({parameters: ['externref']});
  const exn = new WebAssembly.Exception(not_js_tag, [obj]);

  assertSame(obj, instance.exports.catch_legacy(obj));
  assertSame(42, instance.exports.catch_legacy(42));
  assertThrowsEquals(() => instance.exports.catch_legacy(exn), exn);
})();
