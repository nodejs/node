// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --shared-heap --expose-externalize-string --stress-compaction
// Flags: --expose-gc

// Tests per-isolate ExternalString EPT compaction and
// ExternalString -> ThinString slot invalidation during incremental marking
// on both a Worker isolate and the main (shared-space) isolate.

function runIsolateTest(onDone) {
  function check(cond, msg) {
    if (!cond) throw new Error(msg);
  }
  function checkEquals(expected, actual, msg) {
    if (expected !== actual) {
      throw new Error(
          `${msg}: expected ${JSON.stringify(expected)}, ` +
          `got ${JSON.stringify(actual)}`);
    }
  }

  // One 64KB EPT segment holds 8192 entries, so filling it places subsequent
  // target ExternalStrings into a later segment that becomes an evacuation
  // candidate.
  const kSeg1Count = 8192;
  const kDropCount = 600;
  const kThinCount = 240;
  const kSurviveCount = 60;
  const kBallastCount = 6000;

  const kOneByteThinPrefix = 'ept_compact_thin_one_byte_string_';
  const kTwoByteThinPrefix = '\u1234ept_compact_thin_two_byte_string_';
  const kOneByteSurvivePrefix = 'ept_compact_live_one_byte_string_';
  const kTwoByteSurvivePrefix = '\u2345ept_compact_live_two_byte_string_';

  function thinKey(i) {
    return (i % 2 === 0 ? kOneByteThinPrefix : kTwoByteThinPrefix) + i;
  }
  function surviveKey(i) {
    return (i % 2 === 0 ? kOneByteSurvivePrefix : kTwoByteSurvivePrefix) + i;
  }

  // Pre-internalize keys so looking up matching ExternalStrings later
  // transitions them in place to ThinStrings (invalidating their EPT slots).
  const dict = Object.create(null);
  for (let i = 0; i < kThinCount; i++) {
    dict[thinKey(i)] = i;
  }

  // `pin` pushes target strings via the write barrier during marking;
  // `ballast` keeps incremental marking spanning multiple steps.
  const pin = new Array(kThinCount).fill(null);
  const ballast = new Array(kBallastCount);
  for (let i = 0; i < kBallastCount; i++) {
    ballast[i] = {a: i, b: i + 1, c: i + 2, d: i + 3};
  }

  // Allocate in a helper so loop locals leave the stack before dropping seg1
  // entries (for --conservative-stack-scanning).
  function populateExternalStrings() {
    const seg1 = new Array(kSeg1Count);
    for (let i = 0; i < kSeg1Count; i++) {
      const s =
          createExternalizableString('ept_compact_seg1_filler_string_' + i);
      externalizeString(s);
      seg1[i] = s;
    }

    const toThin = new Array(kThinCount);
    for (let i = 0; i < kThinCount; i++) {
      const raw = thinKey(i);
      const s = i % 2 === 0 ? createExternalizableString(raw)
                            : createExternalizableTwoByteString(raw);
      externalizeString(s);
      toThin[i] = s;
    }

    const survivors = new Array(kSurviveCount);
    for (let i = 0; i < kSurviveCount; i++) {
      const raw = surviveKey(i);
      const s = i % 2 === 0 ? createExternalizableString(raw)
                            : createExternalizableTwoByteString(raw);
      externalizeString(s);
      survivors[i] = s;
    }

    return {seg1, toThin, survivors};
  }

  const {seg1, toThin, survivors} = populateExternalStrings();

  // Free entries in segment 1 so the next GC compacts the target segment into
  // it. Re-storing first marks them if incremental marking is already active,
  // preventing premature compaction during this setup GC.
  for (let i = 0; i < kDropCount; i++) {
    seg1[i] = seg1[i];
  }
  seg1.fill(null, 0, kDropCount);
  gc();

  // Start incremental marking (and EPT compaction), then invalidate and
  // compact ExternalStrings while marking is in flight.
  performance.measureMemory();
  setTimeout(() => {
    try {
      // Push `toThin` onto the marking worklist via the write barrier.
      for (let i = 0; i < kThinCount; i++) {
        pin[i] = toThin[i];
      }

      // Interleave allocations and ThinString transitions so incremental
      // marking visits slots (recording evacuation entries) before
      // invalidation, even without concurrent marking.
      const kBatches = 10;
      const kPairCount = kThinCount / 2;
      let scratch = null;
      for (let b = 0; b < kBatches; b++) {
        if (b > 0) {
          for (let k = 0; k < 140; k++) {
            scratch = new Array(128);
          }
        }
        for (let p = b; p < kPairCount; p += kBatches) {
          const even = 2 * p;
          const odd = even + 1;
          checkEquals(even, dict[toThin[even]],
                      'dict lookup for thinned 1-byte string ' + even);
          checkEquals(odd, dict[toThin[odd]],
                      'dict lookup for thinned 2-byte string ' + odd);
        }
      }

      // Finish the compacting GC.
      gc();

      // Verify surviving ExternalStrings still read correctly after compaction.
      for (let i = 0; i < kSurviveCount; i++) {
        const s = survivors[i];
        const expected = surviveKey(i);
        checkEquals(expected.length, s.length, 'survivor length ' + i);
        checkEquals(expected.charCodeAt(0), s.charCodeAt(0),
                    'survivor first char ' + i);
        checkEquals(expected.charCodeAt(expected.length - 1),
                    s.charCodeAt(s.length - 1), 'survivor last char ' + i);
        checkEquals(expected, s, 'survivor content ' + i);
      }

      // Verify thinned strings.
      for (let i = 0; i < kThinCount; i++) {
        const s = toThin[i];
        const expected = thinKey(i);
        checkEquals(expected.length, s.length, 'thinned length ' + i);
        checkEquals(expected.charCodeAt(0), s.charCodeAt(0),
                    'thinned first char ' + i);
        checkEquals(expected, s, 'thinned content ' + i);
      }

      check(seg1.length === kSeg1Count && ballast.length === kBallastCount &&
                pin.length === kThinCount && scratch !== null,
            'liveness check');
      onDone('ok');
    } catch (e) {
      onDone('ERROR: ' + (e && e.stack ? e.stack : e));
    }
  });
}

// Run on a Worker isolate first, keeping it alive while the main isolate runs.
const worker = new Worker(
    `onmessage = function() {}; (${runIsolateTest})(r => postMessage(r));`,
    {type: 'string'});
assertEquals('ok', worker.getMessage());

// Run on the main (shared-space) isolate.
runIsolateTest(result => {
  worker.terminateAndWait();
  assertEquals('ok', result);
});
