// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax --turbofan
// Flags: --no-maglev --no-turbolev

// Reject a corrupted final field descriptor before TurboFan allocates
// a PropertyArray too short for the ensuing field store.

const kHeapObjectTag = 1;
const kTaggedSize = 4;
const kOffsetInWordsBits = 11;
const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const read32 = address => memory.getUint32(address, true);
const write32 = (address, value) => memory.setUint32(address, value, true);

function check(condition, label) {
  if (!condition) throw new Error(label);
}

function makeShape() {
  const object = {};
  object.p0 = 0;
  object.p1 = 1;
  object.p2 = 2;
  object.p3 = 3;
  object.p4 = 4;
  object.p5 = 5;
  object.p6 = 6;
  object.p7 = 7;
  object.p8 = 8;
  object.p9 = 9;
  return object;
}

function grow(object, value) {
  object.extra = value;
}

function findDetails(descriptors, taggedKeys) {
  const result = [];
  const end = descriptors + Sandbox.getSizeOf(Sandbox.getObjectAt(descriptors));
  for (const key of taggedKeys) {
    for (let address = descriptors; address + kTaggedSize < end;
         address += kTaggedSize) {
      if (read32(address) !== key) continue;
      result.push(address + kTaggedSize);
      break;
    }
  }
  return result.length === taggedKeys.length ? result : null;
}

function descriptorDetails(object, keys) {
  const map = read32(Sandbox.getAddressOf(object)) - kHeapObjectTag;
  const taggedKeys = keys.map(key => Sandbox.getAddressOf(key) + kHeapObjectTag);
  for (let address = map + kTaggedSize;
       address < map + 16 * kTaggedSize; address += kTaggedSize) {
    const candidate = read32(address);
    if ((candidate & kHeapObjectTag) === 0) continue;
    if (!Sandbox.isValidObjectAt(candidate - kHeapObjectTag)) continue;
    if (Sandbox.getInstanceTypeOf(
            Sandbox.getObjectAt(candidate - kHeapObjectTag)) !==
        'DESCRIPTOR_ARRAY_TYPE') continue;
    const found = findDetails(candidate - kHeapObjectTag, taggedKeys);
    if (found !== null) return found;
  }
  throw new Error('descriptor array not found');
}

%PrepareFunctionForOptimization(grow);
for (let index = 0; index < 20; index++) grow(makeShape(), index);
const normal = makeShape();
grow(normal, 42);
check(normal.extra === 42, 'normal backing-store growth failed');

const target = makeShape();
const details = descriptorDetails(target, ['p0', 'p1', 'p2', 'p3', 'p9']);
const raw = details.map(read32);
const step = raw[1] - raw[0];
check(step > 0 && (step & (step - 1)) === 0, 'offset step invalid');
check(raw[2] - raw[1] === step && raw[3] - raw[2] === step,
      'in-object offsets are not consecutive');
const offsetShift = Math.log2(step);
const offsetMask = ((1 << kOffsetInWordsBits) - 1) << offsetShift;
const inObjectBit = 1 << (offsetShift + kOffsetInWordsBits);
check((raw[0] & inObjectBit) !== 0, 'first field is not in-object');
check((raw[4] & inObjectBit) === 0, 'last field is not out-of-object');

const firstOffset = (raw[0] & offsetMask) >>> offsetShift;
const lastOffset = (raw[4] & offsetMask) >>> offsetShift;
const computedLength = firstOffset + 1 - 2;
const allocatedLength = computedLength + 3;
const transitionIndex = lastOffset + 1 - 2;
check(computedLength > 0 && transitionIndex >= allocatedLength,
      'shape does not demonstrate a short allocation');

const corrupted =
    ((raw[4] & ~offsetMask) | (firstOffset << offsetShift) | inObjectBit) >>> 0;
write32(details[4], corrupted);
%OptimizeFunctionOnNextCall(grow);
grow(target, 123);
// A successful return means the corrupted descriptor reached the store.
assertUnreachable();
