// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Regression test for trailing ASCII whitespace after multiple-of-64 base64
// inputs in Uint8Array.prototype.setFromBase64 across the <=256 B fast path,
// streaming path, 1-byte/2-byte strings, regular/SharedArrayBuffer targets,
// and non-sandbox builds.

const toTwoByte = (s) => {
  assertTrue(s.length >= 13);
  return (s + '\u0100').slice(0, s.length);
};

// Positive paths: trailing ASCII whitespace at EOF must be counted in `read`
// for all multiple-of-64 lengths (crossing 128/256/2048/4096 char boundaries),
// with or without leading whitespace, across alphabets and lastChunkHandling.
for (const quads of [16, 32, 48, 64, 1024]) {
  const expectedWritten = quads * 3;
  const exactTargets = [
    new Uint8Array(expectedWritten),
    new Uint8Array(new SharedArrayBuffer(expectedWritten)),
  ];
  const oversizedTargets = [
    new Uint8Array(expectedWritten + 32),
    new Uint8Array(new SharedArrayBuffer(expectedWritten + 32)),
  ];

  for (const [alphabet, quad] of [['base64', 'QUJD'], ['base64url', '-_Az']]) {
    const modeOpts = [
      {alphabet, lastChunkHandling: 'loose'},
      {alphabet, lastChunkHandling: 'strict'},
      {alphabet, lastChunkHandling: 'stop-before-partial'},
    ];
    const stopOpts = modeOpts[2];
    const defaultOpts = {alphabet};

    for (const lead of ['', ' ']) {
      const base = lead + quad.repeat(quads);
      const oneByte = base + ' \t\n\r\f ';
      const twoByte = toTwoByte(oneByte);
      assertEquals(oneByte, twoByte);

      for (const input of [oneByte, twoByte]) {
        for (const target of oversizedTargets) {
          for (const opts of modeOpts) {
            const res = target.setFromBase64(input, opts);
            assertEquals(input.length, res.read);
            assertEquals(expectedWritten, res.written);
          }
        }
      }

      // On exact-fit targets, ECMA-262 stops once bytes.length == maxLength
      // without consuming trailing whitespace (see skipped test262
      // trailing-garbage), whereas simdutf currently consumes trailing
      // whitespace at EOF. Verify cross-path parity across 1-byte/2-byte,
      // regular/SharedArrayBuffer, and all lastChunkHandling modes.
      let expectedExactRead;
      for (const input of [oneByte, twoByte]) {
        for (const target of exactTargets) {
          for (const opts of modeOpts) {
            const res = target.setFromBase64(input, opts);
            if (expectedExactRead === undefined) {
              assertTrue(res.read === base.length || res.read === input.length);
              expectedExactRead = res.read;
            }
            assertEquals(expectedExactRead, res.read);
            assertEquals(expectedWritten, res.written);
          }
        }
      }

      // With stop-before-partial, whitespace preceding an unconsumed partial
      // chunk must not be counted in `read`.
      const withPartial = oneByte + 'Zg';
      for (const input of [withPartial, toTwoByte(withPartial)]) {
        for (const target of oversizedTargets) {
          const res = target.setFromBase64(input, stopOpts);
          assertEquals(base.length, res.read);
          assertEquals(expectedWritten, res.written);
        }
      }

      // When the target buffer fills before a subsequent full group, whitespace
      // before that unconsumed group must not be counted in `read`.
      const withMore = oneByte + quad;
      for (const input of [withMore, toTwoByte(withMore)]) {
        for (const target of exactTargets) {
          const res = target.setFromBase64(input, defaultOpts);
          assertEquals(base.length, res.read);
          assertEquals(expectedWritten, res.written);
        }
      }
    }
  }
}

// Negative paths: invalid characters or non-ASCII whitespace after a
// multiple-of-64 prefix + trailing ASCII whitespace must still throw
// SyntaxError (and strict mode must still reject unpadded partial tails).
for (const quads of [16, 32, 64]) {
  const base = 'QUJD'.repeat(quads);
  const target = new Uint8Array(quads * 3 + 32);
  const sharedTarget = new Uint8Array(new SharedArrayBuffer(quads * 3 + 32));

  for (const badSuffix
           of ['   #', '   =', '   \u00a0', '   \u2020', '   \u3000']) {
    const raw = base + badSuffix;
    const inputs =
        badSuffix.charCodeAt(3) > 0xff ? [raw] : [raw, toTwoByte(raw)];
    for (const input of inputs) {
      assertThrows(() => target.setFromBase64(input), SyntaxError);
      assertThrows(() => sharedTarget.setFromBase64(input), SyntaxError);
    }
  }

  const strictPartial = base + '   Zg';
  for (const input of [strictPartial, toTwoByte(strictPartial)]) {
    assertThrows(
        () => target.setFromBase64(input, {lastChunkHandling: 'strict'}),
        SyntaxError);
    assertThrows(
        () => sharedTarget.setFromBase64(input, {lastChunkHandling: 'strict'}),
        SyntaxError);
  }
}
