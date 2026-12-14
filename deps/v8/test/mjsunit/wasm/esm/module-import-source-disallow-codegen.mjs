// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --js-source-phase-imports --allow-natives-syntax

import source mod from '../incrementer.wasm';

%DisallowWasmCodegen(true);

// 1. ESM source-phase imported module remains instantiable in its creation
// context even when dynamic Wasm codegen is disallowed.
{
  const syncInstance = new WebAssembly.Instance(mod);
  assertEquals(42, syncInstance.exports.increment(41));

  assertPromiseResult(
      WebAssembly.instantiate(mod),
      instance => assertEquals(42, instance.exports.increment(41)));
}

// 2. The same ESM module cannot be instantiated in a different realm where
// dynamic Wasm codegen is disallowed.
{
  const otherRealm = Realm.createAllowCrossRealmAccess();
  const otherGlobal = Realm.global(otherRealm);
  otherGlobal.mod = mod;
  const OtherCompileError = Realm.eval(otherRealm, 'WebAssembly.CompileError');

  assertThrows(
      () => Realm.eval(otherRealm, 'new WebAssembly.Instance(mod)'),
      OtherCompileError);

  assertPromiseResult(
      Promise.resolve(Realm.eval(otherRealm, 'WebAssembly.instantiate(mod)')),
      assertUnreachable,
      e => assertInstanceof(e, OtherCompileError));
}

// 3. Round-tripping an ESM module through structured cloning (FromCompiledModule)
// resets `is_esm`, so the cloned module is blocked by %DisallowWasmCodegen(true).
{
  const worker = new Worker(
      'onmessage = function({data}) { postMessage(data); };',
      {type: 'string'});
  worker.postMessage(mod);
  const clonedMod = worker.getMessage();
  worker.terminate();

  assertThrows(
      () => new WebAssembly.Instance(clonedMod),
      WebAssembly.CompileError);

  assertPromiseResult(
      WebAssembly.instantiate(clonedMod),
      assertUnreachable,
      e => assertInstanceof(e, WebAssembly.CompileError));
}
