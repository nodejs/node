// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-gc --allow-natives-syntax --no-turbolev

const u64 = new BigUint64Array([0x0000414141414141n]);
const target_float = new Float64Array(u64.buffer)[0];
let do_gc = false;
function trigger_gc() {
  if (do_gc) gc();
}

const sample_obj = {
  f1: 0.0, f2: 2.0, f3: 4.0, f4: 6.0, f5: 8.0, f6: 10.0,
};
const fb_holder = {cell: null};
fb_holder.cell = {};

function outer(do_call, obj, trig, tf, holder) {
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
  fn.x = 13;
  fn.y = holder.cell;
  const target = box1.f;
  if (do_call) {
    return target(obj, trig, tf);
  }
  return fn;
}

%PrepareFunctionForOptimization(outer);
const fn0 = outer(false, sample_obj, trigger_gc, 1.1, fb_holder);
%PrepareFunctionForOptimization(fn0);
for (let i = 0; i < 5; i++) {
  outer(true, sample_obj, trigger_gc, 1.1, fb_holder);
}
const fn1 = outer(false, sample_obj, trigger_gc, 1.1, fb_holder);
%OptimizeMaglevOnNextCall(fn1);
outer(true, sample_obj, trigger_gc, 1.1, fb_holder);

const donor_obj = {a: 1, b: 2, x: 13, y: null};
donor_obj.y = {};

const mv = new Sandbox.MemoryView(0, 0x100000000);
const u8 = new Uint8Array(mv);
const u16 = new Uint16Array(mv);
const u32 = new Uint32Array(mv);

const kHeapObjectTag = 1;
const kTaggedSize = 4;
const kMapType = Sandbox.getInstanceTypeIdFor('MAP_TYPE');
const kJSObjectType = Sandbox.getInstanceTypeIdFor('JS_OBJECT_TYPE');
const kJSObjectFirstInObjectOffset =
    Sandbox.getFieldOffset(kJSObjectType, 'elements') + kTaggedSize;
const kJSFuncNoProtoType =
    Sandbox.getInstanceTypeIdFor('JS_FUNCTION_WITHOUT_PROTOTYPE_TYPE');
const kDescArrayType = Sandbox.getInstanceTypeIdFor('DESCRIPTOR_ARRAY_TYPE');

const kInstanceTypeOffset = Sandbox.getFieldOffset(kMapType, 'instance_type');
const kInObjectStartOffset = Sandbox.getFieldOffset(
    kMapType, 'inobject_properties_start_or_constructor_function_index');
const kUnusedOffset =
    Sandbox.getFieldOffset(kMapType, 'used_or_unused_instance_size_in_words');
const kDescriptorsOffset =
    Sandbox.getFieldOffset(kMapType, 'instance_descriptors');
const kBackPointerOffset = Sandbox.getFieldOffset(
    kMapType, 'constructor_or_back_pointer_or_native_context');
const kEntriesOffset = Sandbox.getFieldOffset(kDescArrayType, 'entries');
const kContextOffset = Sandbox.getFieldOffset(kJSFuncNoProtoType, 'context');
const kFbCellOffset =
    Sandbox.getFieldOffset(kJSFuncNoProtoType, 'feedback_cell');

function findDetailsAddress(map_addr, key_tagged) {
  const desc = u32[(map_addr + kDescriptorsOffset) >>> 2] - kHeapObjectTag;
  for (let off = kEntriesOffset; off < kEntriesOffset + 32 * kTaggedSize;
       off += 3 * kTaggedSize) {
    if (u32[(desc + off) >>> 2] === key_tagged) {
      return desc + off + kTaggedSize;
    }
  }
  throw new Error('Descriptor not found');
}

gc();

const x_key_tagged = Sandbox.getAddressOf('x') + kHeapObjectTag;
const y_key_tagged = Sandbox.getAddressOf('y') + kHeapObjectTag;

const fn1_addr = Sandbox.getAddressOf(fn1);
const real_fb_cell = u32[(fn1_addr + kFbCellOffset) >>> 2];
u32[(Sandbox.getAddressOf(fb_holder) + kJSObjectFirstInObjectOffset) >>> 2] =
    real_fb_cell;

const donor_map = u32[Sandbox.getAddressOf(donor_obj) >>> 2] - kHeapObjectTag;
const donor_x_details = u32[findDetailsAddress(donor_map, x_key_tagged) >>> 2];
const donor_y_details = u32[findDetailsAddress(donor_map, y_key_tagged) >>> 2];

const map_xy = u32[fn1_addr >>> 2] - kHeapObjectTag;
const map_x = u32[(map_xy + kBackPointerOffset) >>> 2] - kHeapObjectTag;
const map_0 = u32[(map_x + kBackPointerOffset) >>> 2] - kHeapObjectTag;

const saved_it = u16[(map_0 + kInstanceTypeOffset) >>> 1];
const saved_start = u8[map_0 + kInObjectStartOffset];
const saved_unused_0 = u8[map_0 + kUnusedOffset];
const saved_unused_x = u8[map_x + kUnusedOffset];
const x_details_addr = findDetailsAddress(map_x, x_key_tagged);
const y_details_addr = findDetailsAddress(map_xy, y_key_tagged);
const saved_x_details = u32[x_details_addr >>> 2];
const saved_y_details = u32[y_details_addr >>> 2];

// Corrupt fn's closure map chain to JS_OBJECT_TYPE with in-object properties
// aliasing JSFunction::context_ and JSFunction::feedback_cell_.
const start_words = kContextOffset / kTaggedSize;
%OptimizeFunctionOnNextCall(outer);

u16[(map_0 + kInstanceTypeOffset) >>> 1] = kJSObjectType;
u8[map_0 + kInObjectStartOffset] = start_words;
u8[map_0 + kUnusedOffset] = 2;

u16[(map_x + kInstanceTypeOffset) >>> 1] = kJSObjectType;
u8[map_x + kInObjectStartOffset] = start_words;
u8[map_x + kUnusedOffset] = 1;

u16[(map_xy + kInstanceTypeOffset) >>> 1] = kJSObjectType;
u8[map_xy + kInObjectStartOffset] = start_words;

u32[x_details_addr >>> 2] = donor_x_details;
u32[y_details_addr >>> 2] = donor_y_details;

outer(false, sample_obj, trigger_gc, 1.1, fb_holder);

u16[(map_0 + kInstanceTypeOffset) >>> 1] = saved_it;
u8[map_0 + kInObjectStartOffset] = saved_start;
u8[map_0 + kUnusedOffset] = saved_unused_0;

u16[(map_x + kInstanceTypeOffset) >>> 1] = saved_it;
u8[map_x + kInObjectStartOffset] = saved_start;
u8[map_x + kUnusedOffset] = saved_unused_x;

u16[(map_xy + kInstanceTypeOffset) >>> 1] = saved_it;
u8[map_xy + kInObjectStartOffset] = saved_start;

u32[x_details_addr >>> 2] = saved_x_details;
u32[y_details_addr >>> 2] = saved_y_details;

do_gc = true;
outer(true, sample_obj, trigger_gc, target_float, fb_holder);
