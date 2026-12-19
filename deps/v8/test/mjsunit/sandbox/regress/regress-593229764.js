// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-gc --allow-natives-syntax

const u64 = new BigUint64Array([0x0000700012345679n]);
const target_float = new Float64Array(u64.buffer)[0];
let do_gc = false;
function trigger_gc() {
  if (do_gc) gc();
}

const sample_obj = {
  f1: 0.0, f2: 2.0, f3: 4.0, f4: 6.0, f5: 8.0, f6: 10.0,
};

function outer(do_call, obj, trig, tf) {
  const fn = (o, t, target_f) => {
    'use strict';
    const v1 = o.f1 + target_f;
    const v2 = o.f2 + 2.0;
    const v3 = o.f3 + 4.0;
    const v4 = o.f4 + 6.0;
    const v5 = o.f5 + 8.0;
    const v6 = o.f6 + 10.0;
    const v7 = o.f7 + 12.0;
    const v8 = o.f8 + 14.0;
    const v9 = o.f9 + 16.0;
    const v10 = o.f10 + 18.0;
    const v11 = o.f11 + 20.0;
    const v12 = o.f12 + 22.0;
    const v13 = o.f13 + 24.0;
    const v14 = o.f14 + 26.0;
    const v15 = o.f15 + 28.0;
    const v16 = o.f16 + 30.0;
    const v17 = o.f17 + 32.0;
    const v18 = o.f18 + 34.0;
    const v19 = o.f19 + 36.0;
    const v20 = o.f20 + 38.0;
    const v21 = o.f21 + 40.0;
    const v22 = o.f22 + 42.0;
    const v23 = o.f23 + 44.0;
    const v24 = o.f24 + 46.0;
    const v25 = o.f25 + 48.0;
    const v26 = o.f26 + 50.0;
    const v27 = o.f27 + 52.0;
    const v28 = o.f28 + 54.0;
    const v29 = o.f29 + 56.0;
    const v30 = o.f30 + 58.0;
    const v31 = o.f31 + 60.0;
    const v32 = o.f32 + 62.0;
    const v33 = o.f33 + 64.0;
    const v34 = o.f34 + 66.0;
    const v35 = o.f35 + 68.0;
    const v36 = o.f36 + 70.0;
    const s = 0;
    const num = t();
    return v1 + v2 + v3 + v4 + v5 + v6 + v7 + v8 + v9 + v10 +
           v11 + v12 + v13 + v14 + v15 + v16 + v17 + v18 + v19 + v20 +
           s + num;
  };
  const box1 = {f: fn};
  const other_box = {f: null};
  fn.x = 13;
  other_box.f = null;
  const target = box1.f;
  if (do_call) {
    return target(obj, trig, tf);
  }
  return fn;
}

%PrepareFunctionForOptimization(outer);
const fn0 = outer(false, sample_obj, trigger_gc, 1.1);
%PrepareFunctionForOptimization(fn0);
for (let i = 0; i < 5; i++) outer(true, sample_obj, trigger_gc, 1.1);
const fn1 = outer(false, sample_obj, trigger_gc, 1.1);
%OptimizeMaglevOnNextCall(fn1);
outer(true, sample_obj, trigger_gc, 1.1);

// Corrupt 'x' on fn's transition map so its in-object field offset aliases
// JSFunction::context_ (byte offset 20, word offset 5).
const donor_obj = {a: 1, b: 2, x: 13};
const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const kHeapObjectTag = 1;
const kTaggedSize = 4;
const kMapType = Sandbox.getInstanceTypeIdFor('MAP_TYPE');
const kDescArrayType = Sandbox.getInstanceTypeIdFor('DESCRIPTOR_ARRAY_TYPE');
const kUnusedOffset =
    Sandbox.getFieldOffset(kMapType, 'used_or_unused_instance_size_in_words');
const kDescriptorsOffset =
    Sandbox.getFieldOffset(kMapType, 'instance_descriptors');
const kBackPointerOffset = Sandbox.getFieldOffset(
    kMapType, 'constructor_or_back_pointer_or_native_context');
const kEntriesOffset = Sandbox.getFieldOffset(kDescArrayType, 'entries');
const x_key_tagged = Sandbox.getAddressOf('x') + kHeapObjectTag;

function findDetailsAddress(map_addr, key_tagged) {
  const desc = memory.getUint32(map_addr + kDescriptorsOffset, true) -
      kHeapObjectTag;
  for (let off = kEntriesOffset; off < kEntriesOffset + 32 * kTaggedSize;
       off += 3 * kTaggedSize) {
    if (memory.getUint32(desc + off, true) === key_tagged) {
      return desc + off + kTaggedSize;
    }
  }
  throw new Error('Descriptor not found');
}

const donor_map =
    memory.getUint32(Sandbox.getAddressOf(donor_obj), true) - kHeapObjectTag;
const donor_x_details =
    memory.getUint32(findDetailsAddress(donor_map, x_key_tagged), true);

const transition_fn_map =
    memory.getUint32(Sandbox.getAddressOf(fn1), true) - kHeapObjectTag;
const orig_fn_map =
    memory.getUint32(transition_fn_map + kBackPointerOffset, true) -
    kHeapObjectTag;
memory.setUint8(orig_fn_map + kUnusedOffset, 1);
memory.setUint32(
    findDetailsAddress(transition_fn_map, x_key_tagged), donor_x_details, true);

%OptimizeFunctionOnNextCall(outer);
do_gc = true;
outer(true, sample_obj, trigger_gc, target_float);
