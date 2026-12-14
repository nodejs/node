// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing

const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const r32 = addr => mem.getUint32(addr >>> 0, true);
const w32 = (addr, val) => mem.setUint32(addr >>> 0, val >>> 0, true);
const kHeapObjectTag = 1;
const ptr = val => (val & ~3) >>> 0;
const tagged = obj => (Sandbox.getAddressOf(obj) + kHeapObjectTag) >>> 0;

function typeOf(addr) {
  try {
    return Sandbox.getInstanceTypeOfObjectAt(addr);
  } catch (e) {
    return 'invalid';
  }
}

const kJsFuncTypeId = Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE');
const kJsFuncContextOffset = Sandbox.getFieldOffset(kJsFuncTypeId, 'context');
const kFuncContextTypeId =
    Sandbox.getInstanceTypeIdFor('FUNCTION_CONTEXT_TYPE');
const kContextPrevOffset =
    Sandbox.getFieldOffset(kFuncContextTypeId, 'previous');
const kFixedArrayTypeId = Sandbox.getInstanceTypeIdFor('FIXED_ARRAY_TYPE');
const kFixedArrayObjectsOffset =
    Sandbox.getFieldOffset(kFixedArrayTypeId, 'objects');

function nativeContextOf(fn) {
  let ctx = ptr(r32(Sandbox.getAddressOf(fn) + kJsFuncContextOffset));
  while (typeOf(ctx) !== 'NATIVE_CONTEXT_TYPE') {
    ctx = ptr(r32(ctx + kContextPrevOffset));
  }
  return ctx;
}

function findFastInstantiationsCacheDivSlot(nativeContext, div, eventTarget) {
  const nativeContextSize = Sandbox.getSizeOfObjectAt(nativeContext);
  const divTagged = tagged(div);
  const eventTargetTagged = tagged(eventTarget);

  for (let offset = 0; offset < nativeContextSize; offset += 4) {
    const val = r32(nativeContext + offset);
    if ((val & 3) !== kHeapObjectTag) continue;
    const addr = ptr(val);
    if (typeOf(addr) !== 'FIXED_ARRAY_TYPE') continue;

    const size = Sandbox.getSizeOfObjectAt(addr);
    let divSlot = null;
    let foundEventTarget = false;
    for (let slot = addr + kFixedArrayObjectsOffset; slot < addr + size;
         slot += 4) {
      const entry = r32(slot);
      if (entry === divTagged) divSlot = slot;
      if (entry === eventTargetTagged) foundEventTarget = true;
    }
    if (divSlot !== null && foundEventTarget) {
      return divSlot;
    }
  }
  return null;
}

function marker() {}
class SubDiv extends d8.dom.Div {}
const undefinedTagged = tagged(undefined);

const nativeContext = nativeContextOf(marker);
const divSlot = findFastInstantiationsCacheDivSlot(
    nativeContext, d8.dom.Div, d8.dom.EventTarget);
if (divSlot === null) {
  throw new Error('Could not find fast_template_instantiations_cache slot');
}

// Overwrite the cached JSFunction with undefined (a Read-Only HeapObject, so
// no write barrier or GC relocation hazard). Probing the cache via
// InstantiateFunction must reject it via CheckedCast<JSFunction>.
w32(divSlot, undefinedTagged);
new SubDiv();
assertUnreachable();
