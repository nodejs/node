// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing

// Tests that GetInstancePrototype does not invoke arbitrary JavaScript getters
// via JSReceiver::GetProperty when instantiating inheriting or prototype-
// providing FunctionTemplateInfos.

const kHeapObjectTag = 1;
const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const r32 = addr => memory.getUint32(addr, true);
const w32 = (addr, val) => memory.setUint32(addr, val >>> 0, true);
const untag = ptr => ptr & ~kHeapObjectTag;
const tagged = obj => (Sandbox.getAddressOf(obj) + kHeapObjectTag) >>> 0;

const offsetOf = (type, field) =>
    Sandbox.getFieldOffset(Sandbox.getInstanceTypeIdFor(type), field);

const kJsFuncSfiOffset = offsetOf('JS_FUNCTION_TYPE', 'shared_function_info');
const kSfiUntrustedDataOffset =
    offsetOf('SHARED_FUNCTION_INFO_TYPE', 'untrusted_function_data');
const kFtiFlagOffset = offsetOf('FUNCTION_TEMPLATE_INFO_TYPE', 'flag');
const kFtiRareDataOffset =
    offsetOf('FUNCTION_TEMPLATE_INFO_TYPE', 'rare_data');
const kFtiSfiOffset =
    offsetOf('FUNCTION_TEMPLATE_INFO_TYPE', 'shared_function_info');
const kFtiPropListOffset =
    offsetOf('FUNCTION_TEMPLATE_INFO_TYPE', 'property_list');
const kFtiNumPropsOffset =
    offsetOf('FUNCTION_TEMPLATE_INFO_TYPE', 'number_of_properties');
const kRareParentOffset =
    offsetOf('FUNCTION_TEMPLATE_RARE_DATA_TYPE', 'parent_template');
const kRareProtoTemplOffset =
    offsetOf('FUNCTION_TEMPLATE_RARE_DATA_TYPE', 'prototype_template');
const kOtiPropListOffset =
    offsetOf('OBJECT_TEMPLATE_INFO_TYPE', 'property_list');
const kOtiNumPropsOffset =
    offsetOf('OBJECT_TEMPLATE_INFO_TYPE', 'number_of_properties');
const kArrayListObjectsOffset = offsetOf('ARRAY_LIST_TYPE', 'objects');
const kRemovePrototypeBit = 1 << 5;

function ftiOf(fn) {
  const sfiAddr = untag(r32(Sandbox.getAddressOf(fn) + kJsFuncSfiOffset));
  return untag(r32(sfiAddr + kSfiUntrustedDataOffset));
}

function parentTemplateOf(ftiAddr) {
  const rareAddr = untag(r32(ftiAddr + kFtiRareDataOffset));
  return untag(r32(rareAddr + kRareParentOffset));
}

// Obtain EventTarget's FunctionTemplateInfo and borrow NodePrototypeTemplate's
// ArrayList (which holds a valid PropertyKind::kAccessor descriptor tuple) to
// install a JS getter on EventTarget's "prototype" property.
const eventTargetFti = ftiOf(d8.dom.EventTarget);
const divFti = ftiOf(d8.dom.Div);
const nodeFti = parentTemplateOf(parentTemplateOf(parentTemplateOf(divFti)));
const nodeRare = untag(r32(nodeFti + kFtiRareDataOffset));
const nodeProtoTempl = untag(r32(nodeRare + kRareProtoTemplOffset));
const propList = untag(r32(nodeProtoTempl + kOtiPropListOffset));

let getterCalled = false;
function evilPrototypeGetter() {
  getterCalled = true;
  return {};
}

// Repurpose the 4-slot ArrayList entry: [name, details_smi, getter, setter].
w32(propList + kArrayListObjectsOffset, tagged('prototype'));
w32(propList + kArrayListObjectsOffset + 2 * 4, tagged(evilPrototypeGetter));

w32(nodeProtoTempl + kOtiPropListOffset, tagged(undefined));
w32(nodeProtoTempl + kOtiNumPropsOffset, 0);

w32(eventTargetFti + kFtiPropListOffset, propList + kHeapObjectTag);
w32(eventTargetFti + kFtiNumPropsOffset, 1 << 1);

// Case 1: Normal FunctionTemplate (!remove_prototype) whose configured
// properties overwrite "prototype" with a JS accessor. Creating a new Realm
// instantiates Node -> Inherit(EventTarget) -> GetInstancePrototype.
Realm.create();
assertFalse(getterCalled);

// Case 2: Flip remove_prototype and clear cached shared_function_info on
// EventTarget so GetInstancePrototype hits the non-prototype-slot path with a
// JSFunctionWithoutPrototype. It must ignore accessor descriptors and fail the
// CHECK in InstantiateFunction safely without executing JS.
const origFlags = r32(eventTargetFti + kFtiFlagOffset);
w32(eventTargetFti + kFtiFlagOffset, origFlags | kRemovePrototypeBit);
w32(eventTargetFti + kFtiSfiOffset, tagged(undefined));
Realm.create();
assertUnreachable('Corrupted parent prototype should trigger CHECK');
