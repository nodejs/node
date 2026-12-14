// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-gc

// Regression test for issue 573909921:
// Ensure concurrent mutation of in-sandbox base64 string memory does not cause
// out-of-bounds writes in simdutf base64 decoding.
//
// A length of 5460 (84 full 64-char SIMD blocks = 5376 + 84-char tail) spans
// multiple 4 KB chunks (2 chunks for 1-byte, 3 chunks for 2-byte); 10920 spans
// 3 1-byte chunks. Placing 22 spaces before the last SIMD block boundary forces
// simdutf's SIMD loop to backtrack across whitespace while the worker toggles
// characters between spaces and 'A'.

// SeqOneByteString and SeqTwoByteString both inherit directly from SeqString
// with identical header size; Sandbox.getFieldOffset only registers 'chars' on
// SEQ_ONE_BYTE_STRING_TYPE.
const kSeqStringCharsOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('SEQ_ONE_BYTE_STRING_TYPE'), 'chars');

function runConcurrentMutationTest(charLength, isTwoByte, iterations) {
  const maxDecoded = (charLength / 4) * 3;
  const lastBlock = Math.floor((charLength - 65) / 64) * 64;
  const mutateStart = Math.max(0, charLength - 1460);

  const str = isTwoByte ?
      Array(charLength - 1).fill('A').concat(['\u0100']).join('') :
      Array(charLength).fill('A').join('');
  // Promote the string to old space so Scavenger GCs do not relocate it.
  gc();
  gc();
  const expectedType = Sandbox.getInstanceTypeIdFor(
      isTwoByte ? 'SEQ_TWO_BYTE_STRING_TYPE' : 'SEQ_ONE_BYTE_STRING_TYPE');
  assertEquals(expectedType, Sandbox.getInstanceTypeIdOf(str));

  const char_offset = Sandbox.getAddressOf(str) + kSeqStringCharsOffset;
  const byte_length = isTwoByte ? charLength * 2 : charLength;
  const main_chars = isTwoByte ?
      new Uint16Array(new Sandbox.MemoryView(char_offset, byte_length)) :
      new Uint8Array(new Sandbox.MemoryView(char_offset, byte_length));
  if (isTwoByte) main_chars[charLength - 1] = 0x41;  // 'A'

  const shared = new SharedArrayBuffer(4);
  const control = new Int32Array(shared);

  const worker = new Worker(function() {
    onmessage = function(e) {
      const {
        char_offset,
        byte_length,
        charLength,
        mutateStart,
        isTwoByte,
        shared,
      } = e.data;
      const control = new Int32Array(shared);
      const chars = isTwoByte ?
          new Uint16Array(new Sandbox.MemoryView(char_offset, byte_length)) :
          new Uint8Array(new Sandbox.MemoryView(char_offset, byte_length));
      postMessage('ready');

      while (Atomics.load(control, 0) === 0) {
        chars.fill(0x20, mutateStart, charLength - 20);  // space
        chars.fill(0x41, mutateStart, charLength);       // 'A'
      }
    };
  }, {type: 'function'});

  worker.postMessage(
      {char_offset, byte_length, charLength, mutateStart, isTwoByte, shared});
  assertEquals('ready', worker.getMessage());

  const target = new Uint8Array(maxDecoded);
  const sharedTarget = new Uint8Array(new SharedArrayBuffer(maxDecoded));
  const smallTarget = new Uint8Array(100);
  const ops = [
    () => Uint8Array.fromBase64(str),
    () => target.setFromBase64(str),
    () => sharedTarget.setFromBase64(str),
    () => smallTarget.setFromBase64(str),
  ];
  for (let i = 0; i < iterations; i++) {
    main_chars.fill(0x20, lastBlock + 42, lastBlock + 64);
    for (const fn of ops) {
      try {
        fn();
      } catch (e) {
        if (!(e instanceof SyntaxError)) throw e;
      }
    }
  }

  Atomics.store(control, 0, 1);
  worker.terminateAndWait();
}

runConcurrentMutationTest(5460, /*isTwoByte=*/ false, 600);
runConcurrentMutationTest(10920, /*isTwoByte=*/ false, 200);
runConcurrentMutationTest(5460, /*isTwoByte=*/ true, 200);
