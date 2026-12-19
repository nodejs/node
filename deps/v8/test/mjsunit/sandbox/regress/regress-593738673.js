// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --no-wasm-trap-handler --stress-wasm-memory-moving

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Corrupting address_type from kI32 to kI64 must not allow importing a 32-bit
// memory as memory64, converting its BackingStore to kWasmMemory64 on grow, or
// growing it past max_mem32_pages().
{
  const mem32 = new WebAssembly.Memory({initial: 1});
  Sandbox.corruptObjectField(mem32, 'address_type', 1, 8);

  const builder = new WasmModuleBuilder();
  builder.addImportedMemory('m', 'mem', 1, undefined, false, true);
  assertThrows(
      () => builder.instantiate({m: {mem: mem32}}), WebAssembly.LinkError);

  // Relocate via CopyWasmMemory first so we verify the copied BackingStore
  // preserves kWasmMemory32 rather than reading the corrupted address_type.
  assertEquals(1n, mem32.grow(1n));
  assertThrows(() => mem32.grow(0x10000n), RangeError);
}

// Corrupting maximum_pages below the current page count must not underflow
// `max_pages - old_pages` and bypass bounds checks in WasmMemoryObject::Grow.
{
  const memory = new WebAssembly.Memory({initial: 2, maximum: 31415});
  Sandbox.corruptObjectField(memory, 'maximum_pages', 0);
  memory.grow(100);
  assertUnreachable('Process should have been killed.');
}
