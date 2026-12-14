// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-gc

// Tests that the IsolateData MicrotaskQueue cache cannot be abused to obtain a
// dangling MicrotaskQueue* via in-sandbox CppHeapPointerHandle aliasing.

const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const r32 = addr => mem.getUint32(addr, true);
const w32 = (addr, value) => mem.setUint32(addr, value >>> 0, true);
const ptr = value => value & ~3;

function typeOf(addr) {
  try {
    return Sandbox.getInstanceTypeOfObjectAt(addr);
  } catch (e) {
    return 'invalid';
  }
}

const jsFuncTypeId = Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE');
const jsFuncContextOffset = Sandbox.getFieldOffset(jsFuncTypeId, 'context');

function nativeContextOf(fn) {
  const functionAddr = Sandbox.getAddressOf(fn);
  const context = ptr(r32(functionAddr + jsFuncContextOffset));
  if (typeOf(context) === 'NATIVE_CONTEXT_TYPE') return context;
  const candidate = ptr(r32(context + 0x0c));
  if (typeOf(candidate) === 'NATIVE_CONTEXT_TYPE') return candidate;
  for (let offset = 0; offset < 0x40; offset += 4) {
    const value = r32(context + offset);
    if ((value & 1) === 0) continue;
    const maybeNative = ptr(value);
    if (typeOf(maybeNative) === 'NATIVE_CONTEXT_TYPE') return maybeNative;
  }
  throw Error('no native ' + context.toString(16) + ' ' + typeOf(context));
}

const nativeContextTypeId = Sandbox.getInstanceTypeIdFor('NATIVE_CONTEXT_TYPE');
const microtaskQueueOffset =
    Sandbox.getFieldOffset(nativeContextTypeId, 'microtask_queue');
const slotOf = native => native + microtaskQueueOffset;

function main_marker() {}
const mainNative = nativeContextOf(main_marker);
const mainSlot = slotOf(mainNative);
const mainHandle = r32(mainSlot);

Realm.shared = {
  nativeContextOf: nativeContextOf,
  slotOf: slotOf,
  r32: r32
};

function createCustomRealmAndGetSlot() {
  const r = Realm.create({create_own_microtask_queue: true});
  const res = Realm.eval(r, `
    const helpers = Realm.shared;
    function custom_marker() {}
    const native = helpers.nativeContextOf(custom_marker);
    const slot = helpers.slotOf(native);
    [slot, helpers.r32(slot)];
  `);
  return {realm: r, slot: res[0], handle: res[1]};
}

// Alias the custom handle into mainNative, populate the IsolateData cache via
// EnqueueMicrotask, then drop all references to the custom MQ and GC so it is
// swept while mainNative stays alive, then enqueue microtasks in mainNative.
// The custom realm is not disposed; only the GC may invalidate the cache.
{
  const custom = createCustomRealmAndGetSlot();
  // Unlink custom MQ from its own NativeContext.
  w32(custom.slot, 0);
  w32(mainSlot, custom.handle);
  // Populate cache with (mainNative, customMQ).
  Promise.resolve().then(() => {});
  // Restore mainSlot so mainNative no longer traces customMQ during GC.
  w32(mainSlot, mainHandle);
  // Sweep customMQ.
  for (let i = 0; i < 16; i++) {
    gc();
  }
  // Must not dereference freed customMQ.
  for (let i = 0; i < 20; i++) {
    Promise.resolve().then(() => {});
  }
}
