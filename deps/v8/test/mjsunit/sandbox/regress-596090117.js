// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-gc

// Regression test for crbug.com/596090117: concurrently mutating a flattened
// string into a non-flat ConsString with a forged length between
// TryFastCompareStrings and Intl::ToICUUnicodeString must not cause an
// out-of-sandbox read in ICU.

const kSeqTwoByteStringType =
    Sandbox.getInstanceTypeIdFor('SEQ_TWO_BYTE_STRING_TYPE');
const kConsTwoByteStringType =
    Sandbox.getInstanceTypeIdFor('CONS_TWO_BYTE_STRING_TYPE');
const kLengthOffset = Sandbox.getFieldOffset(kSeqTwoByteStringType, 'length');
const kFirstOffset = Sandbox.getFieldOffset(kConsTwoByteStringType, 'first');
const kSecondOffset = Sandbox.getFieldOffset(kConsTwoByteStringType, 'second');

const kPrefixLen = 0x80000;
const kForgedLength = 0x800ffff0;

const s1 = ['a'.repeat(kPrefixLen), '\u0100'].join('');
const s2 = ['a'.repeat(kPrefixLen), '\u0101'].join('');
assertEquals(kSeqTwoByteStringType, Sandbox.getInstanceTypeIdOf(s1));

// Create a non-flat ConsTwoByteString to obtain its map, and a non-empty
// string to use as valid first/second pointers.
const dummy = '\u0100'.repeat(20);
const consTemplate = dummy + '\u0101'.repeat(20);
assertEquals(kConsTwoByteStringType, Sandbox.getInstanceTypeIdOf(consTemplate));

// Warm up the cached default collator for 'en'.
assertEquals(-1, 'a'.localeCompare('b', 'en'));

// Promote strings to old space so minor GC cannot move them while the worker
// mutates s1.
gc();
gc();

const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const s1Addr = Sandbox.getAddressOf(s1);
const seqMap = mem.getUint32(s1Addr, true);
const consMap = mem.getUint32(Sandbox.getAddressOf(consTemplate), true);
const dummyTagged = Sandbox.getAddressOf(dummy) | 1;
const origLength = s1.length;

const shared = new SharedArrayBuffer(16);
const control = new Int32Array(shared);
// control[0]: 0 = idle, 1 = mutate, 2 = stop
Atomics.store(control, 0, 0);

const worker = new Worker(`
  onmessage = function(e) {
    const {shared, s1Addr, consMap, dummyTagged, forgedLength,
           kLengthOffset, kFirstOffset, kSecondOffset} = e.data;
    const control = new Int32Array(shared);
    const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
    postMessage('ready');
    while (true) {
      const state = Atomics.load(control, 0);
      if (state === 2) break;
      if (state === 1) {
        // Wait briefly so String::Flatten and TryFastCompareStrings start on
        // the flat SeqTwoByteString before mutating it into a non-flat
        // ConsTwoByteString.
        for (let j = 0; j < 2000; j++) {}
        mem.setUint32(s1Addr + kFirstOffset, dummyTagged, true);
        mem.setUint32(s1Addr + kSecondOffset, dummyTagged, true);
        mem.setUint32(s1Addr + kLengthOffset, forgedLength, true);
        mem.setUint32(s1Addr, consMap, true);
        Atomics.store(control, 0, 0);
      }
    }
  };
`, {type: 'string'});

worker.postMessage({
  shared,
  s1Addr,
  consMap,
  dummyTagged,
  forgedLength: kForgedLength,
  kLengthOffset,
  kFirstOffset,
  kSecondOffset,
});
assertEquals('ready', worker.getMessage());

try {
  for (let i = 0; i < 100; i++) {
    // Restore s1 to a valid flat SeqTwoByteString before each attempt.
    mem.setUint32(s1Addr, seqMap, true);
    mem.setUint32(s1Addr + kLengthOffset, origLength, true);
    mem.setUint32(s1Addr + kFirstOffset, 0x00610061, true);
    mem.setUint32(s1Addr + kSecondOffset, 0x00610061, true);

    Atomics.store(control, 0, 1);
    s1.localeCompare(s2, 'en');
    while (Atomics.load(control, 0) === 1) {}
  }
} finally {
  Atomics.store(control, 0, 2);
  worker.terminate();
  mem.setUint32(s1Addr, seqMap, true);
  mem.setUint32(s1Addr + kLengthOffset, origLength, true);
  mem.setUint32(s1Addr + kFirstOffset, 0x00610061, true);
  mem.setUint32(s1Addr + kSecondOffset, 0x00610061, true);
}
