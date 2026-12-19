// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Force TurboFan code for serialization.
// Flags: --expose-gc --no-liftoff --no-wasm-lazy-compilation
// Flags: --wasm-wasmfx

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

(function SerializeAndDeserializeModule() {
  print(arguments.callee.name);
  var builder = new WasmModuleBuilder();
  builder.addImportedMemory("", "memory", 1);
  var kSig_v_i = makeSig([kWasmI32], []);
  var signature = builder.addType(kSig_v_i);
  builder.addImport("", "some_value", kSig_i_v);
  builder.addImport("", "writer", signature);

  builder.addFunction("main", kSig_i_i)
    .addBody([
      kExprLocalGet, 0,
      kExprI32LoadMem, 0, 0,
      kExprI32Const, 1,
      kExprCallIndirect, signature, kTableZero,
      kExprLocalGet,0,
      kExprI32LoadMem,0, 0,
      kExprCallFunction, 0,
      kExprI32Add
    ]).exportFunc();

  // writer(mem[i]);
  // return mem[i] + some_value();
  builder.addFunction("_wrap_writer", signature)
    .addBody([
      kExprLocalGet, 0,
      kExprCallFunction, 1]);
  builder.appendToTable([2, 3]);

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var mem_1 = new WebAssembly.Memory({initial: 1});
  var view_1 = new DataView(mem_1.buffer);
  view_1.setInt32(0, 42, true);
  var outval_1;
  var i1 = new WebAssembly.Instance(module, {"":
                                             {some_value: () => 1,
                                              writer: (x) => outval_1 = x ,
                                              memory: mem_1}
                                            });

  assertEquals(43, i1.exports.main(0));

  assertEquals(42, outval_1);
  var buff = d8.wasm.serializeModule(module);
  module = null;
  gc();
  module = d8.wasm.deserializeModule(buff, wire_bytes);

  var mem_2 = new WebAssembly.Memory({initial: 2});
  var view_2 = new DataView(mem_2.buffer);

  view_2.setInt32(0, 50, true);

  var outval_2;
  var i2 = new WebAssembly.Instance(module, {"":
                                             {some_value: () => 1,
                                              writer: (x) => outval_2 = x ,
                                              memory: mem_2}
                                            });

  assertEquals(51, i2.exports.main(0));

  assertEquals(50, outval_2);
  // The instances don't share memory through deserialization.
  assertEquals(43, i1.exports.main(0));
})();

(function DeserializeInvalidObject() {
  print(arguments.callee.name);
  const invalid_buffer = new ArrayBuffer(10);
  const invalid_buffer_view = new Uint8Array(10);

  assertThrows(
      () => d8.wasm.deserializeModule(invalid_buffer, invalid_buffer_view),
      Error, /Trying to deserialize manipulated bytes/);
})();

(function DeserializeManipulatedBytes() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  builder.addFunction('main', kSig_i_v)
      .addBody([kExprI32Const, 42])
      .exportFunc();

  const wire_bytes = builder.toBuffer();
  const module = new WebAssembly.Module(wire_bytes);
  const serialized = d8.wasm.serializeModule(module);

  // Mutating the serialized bytes must be rejected.
  const mutated = serialized.slice(0);
  assertTrue(mutated.byteLength > 0);
  new Uint8Array(mutated)[0] ^= 1;
  assertThrows(
      () => d8.wasm.deserializeModule(mutated, wire_bytes), Error,
      /Trying to deserialize manipulated bytes/);

  // Shifting the boundary between wire_bytes and serialized bytes while keeping
  // their concatenation identical must be rejected.
  const shifted_wire = wire_bytes.subarray(0, wire_bytes.length - 1);
  const shifted_serialized = new Uint8Array(serialized.byteLength + 1);
  shifted_serialized[0] = wire_bytes[wire_bytes.length - 1];
  shifted_serialized.set(new Uint8Array(serialized), 1);
  assertThrows(
      () => d8.wasm.deserializeModule(shifted_serialized.buffer, shifted_wire),
      Error, /Trying to deserialize manipulated bytes/);
})();

(function RelationBetweenModuleAndClone() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  builder.addFunction("main", kSig_i_v)
    .addBody([kExprI32Const, 42])
    .exportFunc();

  var wire_bytes = builder.toBuffer();
  var compiled_module = new WebAssembly.Module(wire_bytes);
  var serialized = d8.wasm.serializeModule(compiled_module);
  var clone = d8.wasm.deserializeModule(serialized, wire_bytes);

  assertNotNull(clone);
  assertFalse(clone == undefined);
  assertFalse(clone == compiled_module);
  assertEquals(clone.constructor, compiled_module.constructor);
})();

(function SerializeWrappersWithSameSignature() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  builder.addFunction("main", kSig_i_v)
    .addBody([kExprI32Const, 42])
    .exportFunc();
  builder.addFunction("main_same_signature", kSig_i_v)
    .addBody([kExprI32Const, 23])
    .exportFunc();

  var wire_bytes = builder.toBuffer();
  var compiled_module = new WebAssembly.Module(wire_bytes);
  var serialized = d8.wasm.serializeModule(compiled_module);
  var clone = d8.wasm.deserializeModule(serialized, wire_bytes);

  assertNotNull(clone);
  assertFalse(clone == undefined);
  assertFalse(clone == compiled_module);
  assertEquals(clone.constructor, compiled_module.constructor);
})();

(function SerializeAfterInstantiation() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  builder.addFunction("main", kSig_i_v)
    .addBody([kExprI32Const, 42])
    .exportFunc();

  var wire_bytes = builder.toBuffer()
  var compiled_module = new WebAssembly.Module(wire_bytes);
  var instance1 = new WebAssembly.Instance(compiled_module);
  var instance2 = new WebAssembly.Instance(compiled_module);
  var serialized = d8.wasm.serializeModule(compiled_module);
  var clone = d8.wasm.deserializeModule(serialized, wire_bytes);

  assertNotNull(clone);
  assertFalse(clone == undefined);
  assertFalse(clone == compiled_module);
  assertEquals(clone.constructor, compiled_module.constructor);
  var instance3 = new WebAssembly.Instance(clone);
  assertFalse(instance3 == undefined);
})();


(function SerializeAfterInstantiationWithMemory() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  builder.addImportedMemory("", "memory", 1);
  builder.addFunction("main", kSig_i_v)
    .addBody([kExprI32Const, 42])
    .exportFunc();

  var wire_bytes = builder.toBuffer()
  var compiled_module = new WebAssembly.Module(wire_bytes);
  var mem_1 = new WebAssembly.Memory({initial: 1});
  var ffi =  {"":{memory:mem_1}};
  var instance1 = new WebAssembly.Instance(compiled_module, ffi);
  var serialized = d8.wasm.serializeModule(compiled_module);
  var clone = d8.wasm.deserializeModule(serialized, wire_bytes);

  assertNotNull(clone);
  assertFalse(clone == undefined);
  assertFalse(clone == compiled_module);
  assertEquals(clone.constructor, compiled_module.constructor);
  var instance2 = new WebAssembly.Instance(clone, ffi);
  assertFalse(instance2 == undefined);
})();

(function GlobalsArePrivateBetweenClones() {
  print(arguments.callee.name);
  var builder = new WasmModuleBuilder();
  builder.addGlobal(kWasmI32, true, false);
  builder.addFunction("read", kSig_i_v)
    .addBody([
      kExprGlobalGet, 0])
    .exportFunc();

  builder.addFunction("write", kSig_v_i)
    .addBody([
      kExprLocalGet, 0,
      kExprGlobalSet, 0])
    .exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var i1 = new WebAssembly.Instance(module);
  // serialize and replace module
  var buff = d8.wasm.serializeModule(module);
  var module_clone = d8.wasm.deserializeModule(buff, wire_bytes);
  var i2 = new WebAssembly.Instance(module_clone);
  i1.exports.write(1);
  i2.exports.write(2);
  assertEquals(1, i1.exports.read());
  assertEquals(2, i2.exports.read());
})();

(function SharedTableTest() {
  print(arguments.callee.name);
  let kTableSize = 3;
  var sig_index1;

  function MakeTableExportingModule(constant) {
    // A module that defines a table and exports it.
    var builder = new WasmModuleBuilder();
    builder.addType(kSig_i_i);
    builder.addType(kSig_i_ii);
    sig_index1 = builder.addType(kSig_i_v);
    var f1 = builder.addFunction("f1", sig_index1)
        .addBody([kExprI32Const, constant]);

    builder.addFunction("main", kSig_i_ii)
      .addBody([
        kExprLocalGet, 0,   // --
        kExprCallIndirect, sig_index1, kTableZero])  // --
      .exportAs("main");

    builder.setTableBounds(kTableSize, kTableSize);
    builder.addActiveElementSegment(0, wasmI32Const(0), [f1.index]);
    builder.addExportOfKind("table", kExternalTable, 0);

    return new WebAssembly.Module(builder.toBuffer());
  }
  var m1 = MakeTableExportingModule(11);

  // Module {m2} imports the table and adds {f2}.
  var builder = new WasmModuleBuilder();
  builder.addType(kSig_i_ii);
  var sig_index2 = builder.addType(kSig_i_v);
  var f2 = builder.addFunction("f2", sig_index2)
    .addBody([kExprI32Const, 22]);

  builder.addFunction("main", kSig_i_ii)
    .addBody([
      kExprLocalGet, 0,   // --
      kExprCallIndirect, sig_index2, kTableZero])  // --
    .exportAs("main");

  builder.addImportedTable("z", "table", kTableSize, kTableSize);
  builder.addActiveElementSegment(0, wasmI32Const(1), [f2.index]);
  var m2_bytes = builder.toBuffer();
  var m2 = new WebAssembly.Module(m2_bytes);

  assertFalse(sig_index1 == sig_index2);

  var i1 = new WebAssembly.Instance(m1);
  var i2 = new WebAssembly.Instance(m2, {z: {table: i1.exports.table}});

  var serialized_m2 = d8.wasm.serializeModule(m2);
  var m2_clone = d8.wasm.deserializeModule(serialized_m2, m2_bytes);

  var m3 = MakeTableExportingModule(33);
  var i3 = new WebAssembly.Instance(m3);
  var i2_prime = new WebAssembly.Instance(m2_clone,
                                          {z: {table: i3.exports.table}});

  assertEquals(11, i1.exports.main(0));
  assertEquals(11, i2.exports.main(0));

  assertEquals(22, i1.exports.main(1));
  assertEquals(22, i2.exports.main(1));

  assertEquals(33, i3.exports.main(0));
  assertEquals(33, i2_prime.exports.main(0));

  assertThrows(() => i1.exports.main(2));
  assertThrows(() => i2.exports.main(2));
  assertThrows(() => i1.exports.main(3));
  assertThrows(() => i2.exports.main(3));
})();

(function StackOverflowAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  var fun = builder.addFunction('main', kSig_v_v);
  fun.addBody([kExprCallFunction, fun.index]);
  fun.exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var instance = new WebAssembly.Instance(module);

  assertThrows(instance.exports.main, RangeError);
})();

(function TrapAfterDeserialization() {
  print(arguments.callee.name);
  function GenerateSerializedModule() {
    const builder = new WasmModuleBuilder();
    builder.addMemory(1, 1);
    builder.addFunction('main', kSig_i_i)
        .addBody([kExprLocalGet, 0, kExprI32LoadMem, 0, 0])
        .exportFunc();
    const wire_bytes = builder.toBuffer();
    const module = new WebAssembly.Module(wire_bytes);
    const buffer = d8.wasm.serializeModule(module);
    return [wire_bytes, buffer];
  }
  const [wire_bytes, buffer] = GenerateSerializedModule();
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  const instance = new WebAssembly.Instance(module);

  assertEquals(0, instance.exports.main(0));
  assertEquals(0, instance.exports.main(kPageSize - 4));
  assertTraps(
      kTrapMemOutOfBounds, _ => instance.exports.main(kPageSize - 3));
})();

(function DirectCallAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  var fun1 = builder.addFunction('fun1', kSig_i_v)
      .addBody([kExprI32Const, 23]);
  var fun2 = builder.addFunction('fun2', kSig_i_v)
      .addBody([kExprI32Const, 42]);
  builder.addFunction('main', kSig_i_v)
      .addBody([kExprCallFunction, fun1.index,
                kExprCallFunction, fun2.index,
                kExprI32Add])
      .exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var instance = new WebAssembly.Instance(module);

  assertEquals(65, instance.exports.main());
})();

(function ImportCallAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  var fun_import = builder.addImport("", "my_import", kSig_i_v);
  var fun = builder.addFunction('fun', kSig_i_v)
      .addBody([kExprI32Const, 23]);
  builder.addFunction('main', kSig_i_v)
      .addBody([kExprCallFunction, fun.index,
                kExprCallFunction, fun_import,
                kExprI32Add])
      .exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var instance = new WebAssembly.Instance(module, {"": {my_import: () => 42 }});

  assertEquals(65, instance.exports.main());
})();

(function BranchTableAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  builder.addFunction('main', kSig_i_i)
      .addBody([kExprBlock, kWasmVoid,
                  kExprBlock, kWasmVoid,
                    kExprBlock, kWasmVoid,
                      kExprBlock, kWasmVoid,
                        kExprBlock, kWasmVoid,
                          kExprBlock, kWasmVoid,
                            kExprBlock, kWasmVoid,
                              kExprLocalGet, 0,
                              kExprBrTable, 6, 0, 1, 2, 3, 4, 5, 6,
                            kExprEnd,
                            kExprI32Const, 3,
                            kExprReturn,
                          kExprEnd,
                          kExprI32Const, 7,
                          kExprReturn,
                        kExprEnd,
                        kExprI32Const, 9,
                        kExprReturn,
                      kExprEnd,
                      kExprI32Const, 11,
                      kExprReturn,
                    kExprEnd,
                    kExprI32Const, 23,
                    kExprReturn,
                  kExprEnd,
                  kExprI32Const, 35,
                  kExprReturn,
                kExprEnd,
                kExprI32Const, 42,
                kExprReturn])
      .exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var instance = new WebAssembly.Instance(module);

  assertEquals(3, instance.exports.main(0));
  assertEquals(7, instance.exports.main(1));
  assertEquals(9, instance.exports.main(2));
  assertEquals(11, instance.exports.main(3));
  assertEquals(23, instance.exports.main(4));
  assertEquals(35, instance.exports.main(5));
  assertEquals(42, instance.exports.main(6));
  assertEquals(42, instance.exports.main(9));
})();

(function MismatchedCompileTimeImports() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  builder.addFunction('f', kSig_i_v).addBody(wasmI32Const(0)).exportFunc();
  const wire_bytes = builder.toBuffer();

  // Serialize the module with *no* builtins.
  const serialized_bytes_no_builtins =
      d8.wasm.serializeModule(new WebAssembly.Module(wire_bytes));

  // Serialize the module *with* builtins.
  const kStringBuiltins = {builtins: ['js-string']};
  let serialized_bytes_string_builtins = d8.wasm.serializeModule(
      new WebAssembly.Module(wire_bytes, kStringBuiltins));

  assertNotEquals(
      new Uint8Array(serialized_bytes_no_builtins),
      new Uint8Array(serialized_bytes_string_builtins));

  // GC old modules, so we actually try deserialization below.
  gc();

  // Deserialization fails on mismatched builtins.
  assertThrows(
      () => d8.wasm.deserializeModule(
          serialized_bytes_string_builtins, wire_bytes),
      Error, /Deserialization failed/);
  assertThrows(
      () => d8.wasm.deserializeModule(
          serialized_bytes_no_builtins, wire_bytes, kStringBuiltins),
      Error, /Deserialization failed/);

  // Exceptions thrown while reading compile-time imports propagate directly.
  assertThrows(
      () => d8.wasm.deserializeModule(
          serialized_bytes_string_builtins, wire_bytes, {
            get builtins() {
              throw new TypeError('custom error');
            }
          }),
      TypeError, /custom error/);

  // Deserialization succeeds on matching builtins.
  assertInstanceof(
      d8.wasm.deserializeModule(serialized_bytes_no_builtins, wire_bytes),
      WebAssembly.Module);
  assertInstanceof(
      d8.wasm.deserializeModule(
          serialized_bytes_string_builtins, wire_bytes, kStringBuiltins),
      WebAssembly.Module);
})();

(function EffectHandlersAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  let tag0_index = builder.addTag(kSig_v_v);
  let tag1_index = builder.addTag(kSig_v_v);
  let cont_index = builder.addCont(kSig_v_v);
  let nop = builder.addFunction("nop", kSig_v_v)
      .addBody([]).exportFunc();
  let suspend_tag0 = builder.addFunction("suspend_tag0", kSig_v_v)
      .addBody([
          kExprSuspend, tag0_index
      ]).exportFunc();
  let suspend_tag1 = builder.addFunction("suspend_tag1", kSig_v_v)
      .addBody([
          kExprSuspend, tag1_index
      ]).exportFunc();
  let resume_sig = builder.addType(makeSig([wasmRefNullType(kSig_v_v)], [kWasmI32]));
  builder.addFunction('resume', resume_sig)
      .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprBlock, kWasmRef, cont_index,
            kExprLocalGet, 0,
            kExprContNew, cont_index,
            kExprResume, cont_index, 2,
              kOnSuspend, tag0_index, 0,
              kOnSuspend, tag1_index, 1,
            kExprI32Const, 1,
            kExprReturn,
          kExprEnd,
          kExprDrop,
          kExprI32Const, 2,
          kExprReturn,
        kExprEnd,
        kExprDrop,
        kExprI32Const, 3,
      ]).exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var instance = new WebAssembly.Instance(module);

  assertEquals(1, instance.exports.resume(instance.exports.nop));
  assertEquals(2, instance.exports.resume(instance.exports.suspend_tag0));
  assertEquals(3, instance.exports.resume(instance.exports.suspend_tag1));
})();

(function SwitchEffectHandlersAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  let tag0 = builder.addTag(kSig_i_v);
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c =
      builder.addType(makeSig([wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);

  let target = builder.addFunction("target", sig_i_c)
      .addBody([...wasmI32Const(42)]);
  let switcher = builder.addFunction("switcher", sig_i_v)
      .addBody([
        kExprRefFunc, target.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, tag0,
        kExprUnreachable,
      ]);
  builder.addDeclarativeElementSegment([target.index, switcher.index]);
  builder.addFunction("resume", kSig_i_v)
      .addBody([
        kExprRefFunc, switcher.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 1,
          kOnSwitch, tag0,
      ]).exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = null;
  gc();
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var instance = new WebAssembly.Instance(module);
  assertEquals(42, instance.exports.resume());
})();

(function MultiSiteEffectHandlerSlicesAfterSerialization() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  let imp0 = builder.addImportedTag('m', 't', kSig_v_v);
  let imp1 = builder.addImportedTag('m', 't', kSig_v_v);
  let tag0 = builder.addTag(kSig_v_v);
  let tag1 = builder.addTag(kSig_v_v);
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_v_v = builder.addCont(sig_v_v);
  let counter = builder.addGlobal(kWasmI32, true, false);

  let susp_imp0 = builder.addFunction('susp_imp0', sig_v_v)
      .addBody([kExprSuspend, imp0]);
  let susp0 = builder.addFunction('susp0', sig_v_v)
      .addBody([
        kExprGlobalGet, counter.index,
        kExprI32Const, 1,
        kExprI32Add,
        kExprGlobalSet, counter.index,
        kExprSuspend, tag0,
      ]);
  let susp1 = builder.addFunction('susp1', sig_v_v)
      .addBody([kExprSuspend, tag1]);
  let forward_susp1 = builder.addFunction('forward_susp1', sig_v_v)
      .addBody([
        kExprRefFunc, susp1.index,
        kExprContNew, cont_v_v,
        kExprResume, cont_v_v, 0,
      ]);
  builder.addDeclarativeElementSegment(
      [susp_imp0.index, susp0.index, susp1.index, forward_susp1.index]);

  // Function with two distinct handled resume sites (plus a 0-handler resume
  // in forward_susp1). Also tests slice-boundary isolation (is_last): calling
  // site 0 with susp1 (or site 1 with susp0) must trap instead of bleeding
  // into the adjacent slice.
  builder.addFunction('multi', kSig_i_ii)
      .addBody([
        kExprBlock, kWasmRef, cont_v_v,
          kExprBlock, kWasmRef, cont_v_v,
            kExprLocalGet, 0,
            kExprIf, kWasmVoid,
              kExprRefFunc, susp0.index,
              kExprRefFunc, susp1.index,
              kExprLocalGet, 1,
              kExprSelectWithType, 1, kWasmRef, sig_v_v,
              kExprContNew, cont_v_v,
              kExprResume, cont_v_v, 1,
                kOnSuspend, tag0, 1,
              kExprI32Const, 0,
              kExprReturn,
            kExprElse,
              kExprRefFunc, forward_susp1.index,
              kExprRefFunc, susp0.index,
              kExprLocalGet, 1,
              kExprSelectWithType, 1, kWasmRef, sig_v_v,
              kExprContNew, cont_v_v,
              kExprResume, cont_v_v, 1,
                kOnSuspend, tag1, 2,
              kExprI32Const, 0,
              kExprReturn,
            kExprEnd,
            kExprI32Const, 0,
            kExprReturn,
          kExprEnd,
          kExprResume, cont_v_v, 0,
          kExprI32Const, 10,
          kExprReturn,
        kExprEnd,
        kExprResume, cont_v_v, 0,
        kExprI32Const, 20,
      ]).exportFunc();

  // Exercises tag-signature SBXCHECK_EQ on the deserialized slow path
  // (same instance, aliased imported tag with differing index).
  builder.addFunction('aliased_import', kSig_i_v)
      .addBody([
        kExprBlock, kWasmRef, cont_v_v,
          kExprBlock, kWasmRef, cont_v_v,
            kExprRefFunc, susp_imp0.index,
            kExprContNew, cont_v_v,
            kExprResume, cont_v_v, 2,
              kOnSuspend, imp1, 0,
              kOnSuspend, imp0, 1,
            kExprI32Const, 0,
            kExprReturn,
          kExprEnd,
          kExprResume, cont_v_v, 0,
          kExprI32Const, 1,
          kExprReturn,
        kExprEnd,
        kExprDrop,
        kExprI32Const, 2,
      ]).exportFunc();

  // Top-tested canonical loop (exact trip count 3) so Turboshaft full loop
  // unrolling duplicates this handled resume site into 3 dominating sites.
  // {susp0} increments {counter} on every suspend so returning {counter} proves
  // all 3 unrolled sites execute in sequence rather than constant-folding to 3.
  builder.addFunction('loop_resume', kSig_i_v)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprI32Const, 0,
        kExprGlobalSet, counter.index,
        kExprBlock, kWasmVoid,
          kExprLoop, kWasmVoid,
            kExprLocalGet, 0,
            kExprI32Const, 3,
            kExprI32GeS,
            kExprBrIf, 1,
            kExprBlock, kWasmRef, cont_v_v,
              kExprRefFunc, susp0.index,
              kExprContNew, cont_v_v,
              kExprResume, cont_v_v, 1,
                kOnSuspend, tag0, 0,
              kExprLocalGet, 0,
              kExprReturn,
            kExprEnd,
            kExprDrop,
            kExprLocalGet, 0,
            kExprI32Const, 1,
            kExprI32Add,
            kExprLocalSet, 0,
            kExprBr, 0,
          kExprEnd,
        kExprEnd,
        kExprGlobalGet, counter.index,
      ]).exportFunc();

  var wire_bytes = builder.toBuffer();
  var module = new WebAssembly.Module(wire_bytes);
  var buffer = d8.wasm.serializeModule(module);
  module = null;
  gc();
  module = d8.wasm.deserializeModule(buffer, wire_bytes);
  var shared_tag = new WebAssembly.Tag({parameters: []});
  var instance = new WebAssembly.Instance(module, {m: {t: shared_tag}});
  assertEquals(10, instance.exports.multi(1, 1));
  assertEquals(20, instance.exports.multi(0, 1));
  assertThrows(
      () => instance.exports.multi(1, 0), WebAssembly.RuntimeError,
      /WasmFX: unhandled suspend/);
  assertThrows(
      () => instance.exports.multi(0, 0), WebAssembly.RuntimeError,
      /WasmFX: unhandled suspend/);
  assertEquals(1, instance.exports.aliased_import());
  assertEquals(3, instance.exports.loop_resume());
})();
