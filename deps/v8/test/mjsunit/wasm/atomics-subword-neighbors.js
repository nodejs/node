// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Every sub-word atomic RMW operator at every offset in a doubleword, checking
// the value returned, the value stored, and that the bytes beside the operand
// are left alone. Sub-word atomics are a masked update of a wider word on
// architectures without sub-word LR/SC, and the neighbouring bytes are where
// a wrong mask or a clobbered register shows.

const kOps = ['Add', 'Sub', 'And', 'Or', 'Xor', 'Exchange', 'CompareExchange'];
const kModel = {
  Add: (a, b) => a + b,
  Sub: (a, b) => a - b,
  And: (a, b) => a & b,
  Or: (a, b) => a | b,
  Xor: (a, b) => a ^ b,
  Exchange: (a, b) => b,
};
const kValues = [0n, 1n, 0x80n, 0xffn, 0x8000n, 0xffffn, 0x89abcdefn,
                 0x0123456789abcdefn];
const kBase = 16;
const kCheckedBytes = 48;

const defs = [];
for (const type of ['I32', 'I64']) {
  for (const size of type == 'I32' ? [8, 16] : [8, 16, 32]) {
    for (const op of kOps) {
      defs.push({type, size, op, name: type + op + size,
                 opcode: eval(`kExpr${type}Atomic${op}${size}U`)});
    }
  }
}

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1, true);
builder.exportMemoryAs('memory');
for (const def of defs) {
  const t = def.type == 'I32' ? kWasmI32 : kWasmI64;
  const is_cmpxchg = def.op == 'CompareExchange';
  const sig = makeSig(is_cmpxchg ? [kWasmI32, t, t] : [kWasmI32, t], [t]);
  const body = [kExprLocalGet, 0, kExprLocalGet, 1];
  if (is_cmpxchg) body.push(kExprLocalGet, 2);
  body.push(kAtomicPrefix, def.opcode, Math.log2(def.size / 8), 0);
  builder.addFunction(def.name, sig).addBody(body).exportFunc();
}
const instance = builder.instantiate();
const memory = new Uint8Array(instance.exports.memory.buffer);
const view = new DataView(instance.exports.memory.buffer);

function read(addr, size) {
  switch (size) {
    case 8: return BigInt(view.getUint8(addr));
    case 16: return BigInt(view.getUint16(addr, true));
    case 32: return BigInt(view.getUint32(addr, true));
  }
}

function write(addr, size, value) {
  switch (size) {
    case 8: return view.setUint8(addr, Number(value));
    case 16: return view.setUint16(addr, Number(value), true);
    case 32: return view.setUint32(addr, Number(value), true);
  }
}

function check(def) {
  const func = instance.exports[def.name];
  const bytes = def.size / 8;
  const mask = (1n << BigInt(def.size)) - 1n;
  const high = 0xa5a5a5a5a5a5a5a5n & ~mask;
  const initials = [...new Set(kValues.map(v => v & mask))];
  const arg = v => def.type == 'I32' ? Number(BigInt.asIntN(32, v)) : v;
  memory.fill(0x5a, 0, kCheckedBytes);
  for (let addr = kBase; addr < kBase + 8; addr += bytes) {
    for (const initial of initials) {
      for (const operand of kValues) {
        // For compare-exchange, once with the expected value matching and
        // once with it differing, each with and without bits above the
        // operand, which the comparison ignores.
        const expecteds = def.op == 'CompareExchange' ?
            [initial, initial ^ 1n, initial | high, initial ^ 1n | high] :
            [0n];
        for (const expected of expecteds) {
          const where = () => `${def.name} at ${addr}, initial ${initial}, ` +
              `operand ${operand}, expected ${expected}`;
          write(addr, def.size, initial);
          let old, want;
          if (def.op == 'CompareExchange') {
            old = func(addr, arg(expected), arg(operand));
            want = (expected & mask) == initial ? operand & mask : initial;
          } else {
            old = func(addr, arg(operand));
            want = kModel[def.op](initial, operand) & mask;
          }
          old = BigInt(old);
          if (old !== initial) assertEquals(initial, old, where());
          const stored = read(addr, def.size);
          if (stored !== want) assertEquals(want, stored, where());
          for (let i = 0; i < kCheckedBytes; i++) {
            if (i == addr) i += bytes;
            if (memory[i] != 0x5a) assertEquals(0x5a, memory[i], where());
          }
          memory.fill(0x5a, addr, addr + bytes);
        }
      }
    }
  }
}

// Once in whatever tier the functions start in, and once optimized.
for (const def of defs) check(def);
for (const def of defs) %WasmTierUpFunction(instance.exports[def.name]);
for (const def of defs) check(def);
