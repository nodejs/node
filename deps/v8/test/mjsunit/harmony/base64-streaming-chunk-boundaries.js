// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Test Uint8Array.fromBase64 and Uint8Array.prototype.setFromBase64 across
// streaming chunk boundaries (2048 chars for 2-byte, 4096 chars for 1-byte
// with a 4 KB buffer, plus 256-byte small-target streaming), covering
// 1-byte/2-byte inputs, regular/SharedArrayBuffer targets, padding and
// whitespace splits, incremental small-target decoding, and invalid inputs.

const toTwoByte = (s) => {
  // SlicedString::kMinLength is 13; shorter slices flatten back to 1-byte.
  assertTrue(s.length >= 13);
  return (s + '\u0100').slice(0, s.length);
};

// 1. Basic edge cases (empty, whitespace-only, 1-byte and 2-byte inputs):
{
  assertEquals(0, Uint8Array.fromBase64('').length);
  const target = new Uint8Array(10);
  const res = target.setFromBase64('');
  assertEquals(0, res.read);
  assertEquals(0, res.written);

  const sharedEmpty = new Uint8Array(new SharedArrayBuffer(10));
  const sharedRes = sharedEmpty.setFromBase64('');
  assertEquals(0, sharedRes.read);
  assertEquals(0, sharedRes.written);

  assertEquals(0, Uint8Array.fromBase64('   \n\t\r ').length);
  assertEquals(3, Uint8Array.fromBase64('AAAA').length);

  // Length >= SlicedString::kMinLength keeps SLICED_TWO_BYTE_STRING_TYPE.
  const twoByteValid = toTwoByte('AQID'.repeat(10));
  const u8 = Uint8Array.fromBase64(twoByteValid);
  assertEquals(30, u8.length);
  assertEquals([1, 2, 3], Array.from(u8.subarray(0, 3)));
  assertEquals([1, 2, 3], Array.from(u8.subarray(27, 30)));

  for (const buf
           of [new Uint8Array(30),
               new Uint8Array(new SharedArrayBuffer(30)),
  ]) {
    const r = buf.setFromBase64(twoByteValid);
    assertEquals(40, r.read);
    assertEquals(30, r.written);
    assertEquals([1, 2, 3], Array.from(buf.subarray(0, 3)));
  }

  const twoByteInvalid = 'AAAA\u1234';
  assertThrows(() => Uint8Array.fromBase64(twoByteInvalid), SyntaxError);
  assertThrows(() => target.setFromBase64(twoByteInvalid), SyntaxError);
  assertThrows(() => sharedEmpty.setFromBase64(twoByteInvalid), SyntaxError);
}

// 2. Splits across 2048-char (2-byte) and 4096-char (1-byte) 4 KB boundaries:
for (const boundary of [2048, 4096]) {
  const baseQuads = (boundary - 4) / 4;
  const prefix = 'QUJD'.repeat(baseQuads);  // Decodes to 'ABC' repeated.
  const prefixBytes = baseQuads * 3;
  const regularBuf = new Uint8Array(prefixBytes + 8);
  const sharedBuf = new Uint8Array(new SharedArrayBuffer(prefixBytes + 8));
  const bufs = [regularBuf, sharedBuf];

  for (const ws of [0, 1, 2, 3, 4, 5]) {
    const pad = ' '.repeat(ws);

    // Padded 2+2 group ('Zg==') split across the chunk boundary.
    const padded2 = prefix + pad + 'Zg==';
    for (const input of [padded2, toTwoByte(padded2)]) {
      for (const lastChunkHandling
               of ['loose', 'strict', 'stop-before-partial']) {
        const out = Uint8Array.fromBase64(input, {lastChunkHandling});
        assertEquals(prefixBytes + 1, out.length);
        assertEquals(102, out[prefixBytes]);

        for (const buf of bufs) {
          buf[prefixBytes] = 0xff;
          const r = buf.setFromBase64(input, {lastChunkHandling});
          assertEquals(input.length, r.read);
          assertEquals(prefixBytes + 1, r.written);
          assertEquals(102, buf[prefixBytes]);
        }
      }
    }

    // Padded 3+1 group ('Zm8=') split across the chunk boundary.
    const padded3 = prefix + pad + 'Zm8=';
    for (const input of [padded3, toTwoByte(padded3)]) {
      const out = Uint8Array.fromBase64(input, {lastChunkHandling: 'strict'});
      assertEquals(prefixBytes + 2, out.length);
      assertEquals(102, out[prefixBytes]);
      assertEquals(111, out[prefixBytes + 1]);

      // OUTPUT_BUFFER_TOO_SMALL with consumed <= carry_len on final group.
      for (const buf of bufs) {
        const smallView = buf.subarray(0, prefixBytes + 1);
        smallView[prefixBytes] = 0xff;
        const r = smallView.setFromBase64(input);
        assertEquals(prefix.length, r.read);
        assertEquals(prefixBytes, r.written);
        assertEquals(0xff, smallView[prefixBytes]);
      }
    }

    // Unpadded 2- and 3-char tails ('Zg', 'Zm8') in loose, strict, and
    // stop-before-partial modes (exercises input.size() % 4 remainders 2 & 3).
    for (const [tail, expectedBytes] of [
             ['Zg', [102]],
             ['Zm8', [102, 111]],
    ]) {
      const raw = prefix + pad + tail;
      for (const input of [raw, toTwoByte(raw)]) {
        const looseOut =
            Uint8Array.fromBase64(input, {lastChunkHandling: 'loose'});
        assertEquals(prefixBytes + expectedBytes.length, looseOut.length);
        assertEquals(expectedBytes, Array.from(looseOut.subarray(prefixBytes)));

        assertThrows(
            () => Uint8Array.fromBase64(input, {lastChunkHandling: 'strict'}),
            SyntaxError);

        const rStop = regularBuf.setFromBase64(
            input, {lastChunkHandling: 'stop-before-partial'});
        assertEquals(prefix.length, rStop.read);
        assertEquals(prefixBytes, rStop.written);
      }
    }

    // Complete group + trailing partial chunk on the last iteration
    // (exercises r.count > carry_len with stop-before-partial on final chunk).
    const fullThenPartial = prefix + pad + 'QUJD  Zg';
    for (const input of [fullThenPartial, toTwoByte(fullThenPartial)]) {
      const r = regularBuf.setFromBase64(
          input, {lastChunkHandling: 'stop-before-partial'});
      assertEquals(prefix.length + pad.length + 4, r.read);
      assertEquals(prefixBytes + 3, r.written);
    }

    // OUTPUT_BUFFER_TOO_SMALL with consumed > carry_len across boundary.
    const twoFullGroups = prefix + pad + 'QUJDQUJD';
    for (const input of [twoFullGroups, toTwoByte(twoFullGroups)]) {
      for (const buf of bufs) {
        const view = buf.subarray(0, prefixBytes + 4);
        view[prefixBytes + 3] = 0xff;
        const r = view.setFromBase64(input);
        assertEquals(prefix.length + pad.length + 4, r.read);
        assertEquals(prefixBytes + 3, r.written);
        assertEquals(0xff, view[prefixBytes + 3]);
      }
    }

    // Partial padding 'Zg=' succeeds in stop-before-partial, throws in loose
    // and strict.
    const partialPad = prefix + pad + 'Zg=';
    for (const input of [partialPad, toTwoByte(partialPad)]) {
      const r = regularBuf.setFromBase64(
          input, {lastChunkHandling: 'stop-before-partial'});
      assertEquals(prefix.length, r.read);
      assertEquals(prefixBytes, r.written);
      for (const lastChunkHandling of ['loose', 'strict']) {
        assertThrows(
            () => Uint8Array.fromBase64(input, {lastChunkHandling}),
            SyntaxError);
      }
    }

    // Invalid tails across boundary; verify setFromBase64 writes preceding
    // valid chunks before throwing SyntaxError.
    for (const [badTail, opts] of [
             ['Zg==#', {}],
             ['Zg===', {}],
             ['Zg=A', {}],
             ['Z', {}],
             ['Z=', {}],
             ['Zh==', {lastChunkHandling: 'strict'}],
    ]) {
      const raw = prefix + pad + badTail;
      for (const input of [raw, toTwoByte(raw)]) {
        assertThrows(() => Uint8Array.fromBase64(input, opts), SyntaxError);
        for (const buf of bufs) {
          buf[0] = 0xff;
          buf[prefixBytes - 1] = 0xff;
          buf[prefixBytes] = 0xff;
          assertThrows(() => buf.setFromBase64(input, opts), SyntaxError);
          assertEquals(65, buf[0]);
          assertEquals(67, buf[prefixBytes - 1]);
          if (buf === sharedBuf) {
            assertEquals(0xff, buf[prefixBytes]);
          } else {
            // Upstream simdutf's ARM64/LSX/LASX leftover loop writes 4 bytes
            // per quad (zeroing buf[prefixBytes] in oversized buffers), so
            // check that 'Zg=='/'Zh==' (decoded byte 102) was not written.
            assertNotEquals(102, buf[prefixBytes]);
          }
        }
      }
    }
  }
}

// 3. Long whitespace runs (> 8 KB), incremental small-buffer streaming, and
//    base64url alphabet:
{
  const longWs = ' '.repeat(10000);
  for (const make of [(s) => s, toTwoByte]) {
    assertEquals(0, Uint8Array.fromBase64(make(longWs)).length);

    const splitGroup = make('Z' + longWs + 'm' + longWs + '9v');
    assertEquals(
        [102, 111, 111], Array.from(Uint8Array.fromBase64(splitGroup)));

    // Small target with long whitespace between characters (tests backoff).
    const smallSplit = new Uint8Array(3);
    const smallSplitRes = smallSplit.setFromBase64(splitGroup);
    assertEquals(splitGroup.length, smallSplitRes.read);
    assertEquals(3, smallSplitRes.written);
    assertEquals([102, 111, 111], Array.from(smallSplit));

    const splitPad = make('Zg' + longWs + '=' + longWs + '=' + longWs);
    const padBuf = new Uint8Array(1);
    const padRes = padBuf.setFromBase64(splitPad);
    assertEquals(splitPad.length, padRes.read);
    assertEquals(1, padRes.written);
    assertEquals(102, padBuf[0]);

    assertThrows(
        () => new Uint8Array(1).setFromBase64(make('Zg==' + longWs + '#')),
        SyntaxError);

    // Trailing whitespace before an unconsumed partial chunk is not counted in
    // `read`; trailing whitespace to EOF is counted.
    const trailPartial = make('QUJD'.repeat(2048) + longWs + 'Zg');
    const rPartial = new Uint8Array(7000).setFromBase64(
        trailPartial, {lastChunkHandling: 'stop-before-partial'});
    assertEquals(8192, rPartial.read);
    assertEquals(6144, rPartial.written);

    const trailEof = make('QUJD'.repeat(2048) + longWs);
    const rEof = new Uint8Array(7000).setFromBase64(trailEof);
    assertEquals(trailEof.length, rEof.read);
    assertEquals(6144, rEof.written);

    // Exact chunk capacity filled before long whitespace + more base64.
    const trailMore = make('QUJD'.repeat(2048) + longWs + 'QUJD');
    const rFull = new Uint8Array(6144).setFromBase64(trailMore);
    assertEquals(8192, rFull.read);
    assertEquals(6144, rFull.written);

    // Incremental setFromBase64 streaming into a small fixed buffer.
    let remaining = make('QUJD'.repeat(2500) + 'Zm8=');
    const smallChunk = new Uint8Array(64);
    let totalDecoded = 0;
    while (remaining.length > 0) {
      const r = smallChunk.setFromBase64(
          remaining, {lastChunkHandling: 'stop-before-partial'});
      assertTrue(r.read > 0);
      totalDecoded += r.written;
      remaining = remaining.slice(r.read);
    }
    assertEquals(7502, totalDecoded);

    // Final streaming chunk ending on an exact 64-char SIMD block followed by
    // trailing whitespace (carried 2 chars + 62 chars = 64, total non-trailing
    // length % 64 != 0) across both 4 KB and 8 KB boundaries.
    for (const quadsBefore of [1023, 2047]) {
      const trail64 = make(
          'QUJD'.repeat(quadsBefore) + '  QU' +
          'JD' +
          'QUJD'.repeat(15) + '   ');
      const rTrail64 = new Uint8Array(7000).setFromBase64(trail64);
      assertEquals(trail64.length, rTrail64.read);
      assertEquals((quadsBefore + 16) * 3, rTrail64.written);
    }

    // base64url alphabet across chunk boundary (valid and invalid '+').
    const urlOk = make('-_Az'.repeat(2100));
    assertEquals(
        6300, Uint8Array.fromBase64(urlOk, {alphabet: 'base64url'}).length);
    assertThrows(
        () => Uint8Array.fromBase64(
            make('-_Az'.repeat(2100) + 'AB+D'), {alphabet: 'base64url'}),
        SyntaxError);
  }
}

// 4. Exact-fit targets must not depend on leading whitespace layout (exercises
//    both the <=256 B small-buffer path and the streaming path). Note: the
//    trailing-whitespace read count and trailing-garbage SyntaxError assertions
//    pin current simdutf behavior (see skipped test262 trailing-garbage) to
//    verify parity between sandbox and non-sandbox builds.
{
  for (const lead of [0, 3, 4, 300]) {
    const ws = ' '.repeat(lead);
    const exactWs = ws + 'QUJD ';
    const r = new Uint8Array(3).setFromBase64(exactWs);
    assertEquals(exactWs.length, r.read);
    assertEquals(3, r.written);

    for (const trailing of ['####', 'Q', '=']) {
      assertThrows(
          () => new Uint8Array(3).setFromBase64(ws + 'QUJD' + trailing),
          SyntaxError);
    }

    const rMore = new Uint8Array(3).setFromBase64(ws + 'QUJD    QUJD');
    assertEquals(lead + 4, rMore.read);
    assertEquals(3, rMore.written);
  }
}

// 5. Two-byte non-ASCII characters whose low byte matches ASCII whitespace
//    (U+2020 -> 0x20), base64 'A' (U+0141 -> 0x41), or '=' (U+013D -> 0x3D)
//    after the 2048-char two-byte chunk boundary and in tail positions:
{
  const prefix2b = 'QUJD'.repeat(512);  // 2048 chars (exact 4 KB 2-byte chunk)
  const buf = new Uint8Array(1700);
  const sharedBuf = new Uint8Array(new SharedArrayBuffer(1700));
  for (const badChar of ['\u2020', '\u0141', '\u013d']) {
    for (const bad
             of [prefix2b + badChar + 'QUJD',
                 prefix2b + 'QUJD' + badChar,
                 prefix2b + 'Zg=' + badChar,
                 prefix2b + 'Zg==' + badChar,
    ]) {
      assertThrows(() => Uint8Array.fromBase64(bad), SyntaxError);
      assertThrows(() => buf.setFromBase64(bad), SyntaxError);
      assertThrows(() => sharedBuf.setFromBase64(bad), SyntaxError);
    }
  }
}

// 6. Calling fromBase64 / setFromBase64 near the stack limit throws RangeError
//    cleanly instead of overflowing the C++ stack. Avoid calling JS helpers
//    inside catch while still at the stack limit so lazy compilation cannot
//    cascade StackOverflow exceptions across frames.
{
  const big = 'QUJD'.repeat(2048);
  const target = new Uint8Array(6144);
  const sharedTarget = new Uint8Array(new SharedArrayBuffer(6144));
  let outerErr, err1, err2, err3;
  function recurse() {
    try {
      return recurse();
    } catch (e) {
      outerErr = e;
      try {
        Uint8Array.fromBase64(big);
      } catch (err) {
        err1 = err;
      }
      try {
        target.setFromBase64(big);
      } catch (err) {
        err2 = err;
      }
      try {
        sharedTarget.setFromBase64(big);
      } catch (err) {
        err3 = err;
      }
    }
  }
  recurse();
  assertInstanceof(outerErr, RangeError);
  for (const err of [err1, err2, err3]) {
    if (err !== undefined) {
      assertInstanceof(err, RangeError);
    }
  }
}
