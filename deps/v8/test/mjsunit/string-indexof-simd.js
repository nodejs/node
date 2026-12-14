// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string

function refIndexOf(s, p, from = 0) {
  from = Math.max(0, from);
  if (p.length === 0) return from <= s.length ? from : -1;
  for (let i = from; i <= s.length - p.length; i++) {
    let ok = true;
    for (let j = 0; j < p.length; j++) {
      if (s.charCodeAt(i + j) !== p.charCodeAt(j)) {
        ok = false;
        break;
      }
    }
    if (ok) return i;
  }
  return -1;
}

function refSplit(s, p) {
  const result = [];
  let from = 0;
  let i;
  while ((i = refIndexOf(s, p, from)) !== -1) {
    result.push(s.slice(from, i));
    from = i + p.length;
  }
  result.push(s.slice(from));
  return result;
}

function checkIndexOf(s, p, from) {
  assertEquals(refIndexOf(s, p, from), s.indexOf(p, from));
}

// split() runs repeated searches on one StringSearch object, so it also covers
// a strategy switch carrying over to later searches.
function checkSplit(s, p) {
  assertEquals(refSplit(s, p), s.split(p));
}

// 1. Pattern lengths and candidate counts around the 16- and 32-byte SIMD
//    blocks and the overlapping tail. On a background of the first pattern
//    character, the first two candidates are checked before the kernel, which
//    then runs if at least 64 candidates remain.
const kPatternLengths = [1, 2, 3, 4, 6, 7, 15, 16, 17, 31, 32, 33, 48, 65];
const kCandidates = [
  1, 2, 15, 16, 17, 31, 32, 33, 47, 48, 49, 63, 64, 65, 66, 67, 95, 96, 97,
  98, 129, 130, 131
];
for (const patLen of kPatternLengths) {
  const pat =
      'A' + 'x'.repeat(Math.max(0, patLen - 2)) + (patLen > 1 ? 'Z' : '');
  for (const cand of kCandidates) {
    const subjLen = patLen + cand - 1;
    const positions =
        new Set([0, 1, 2, 17, 18, 33, 34, 65, 66, 97, 98, cand - 1]);

    checkIndexOf('b'.repeat(subjLen), pat, 0);
    checkSplit('b'.repeat(subjLen), pat);

    // False positives every patLen positions: first and last characters
    // match, the middle differs.
    if (patLen >= 3) {
      const fpUnit = 'A' + 'y'.repeat(patLen - 2) + 'Z';
      const fp =
          fpUnit.repeat(Math.ceil(subjLen / patLen) + 1).slice(0, subjLen);
      checkIndexOf(fp, pat, 0);
      checkSplit(fp, pat);
    }

    // Every position is a false positive, which exhausts the work budget for
    // patterns of length >= 7.
    if (patLen >= 2) {
      const bailPat = 'A' + 'x'.repeat(patLen - 2) + 'A';
      checkIndexOf('A'.repeat(subjLen), bailPat, 0);
      checkSplit('A'.repeat(subjLen), bailPat);
      for (const pos of positions) {
        if (pos >= cand) continue;
        const s =
            'A'.repeat(pos) + bailPat + 'A'.repeat(subjLen - pos - patLen);
        checkIndexOf(s, bailPat, 0);
        checkSplit(s, bailPat);
      }
    }

    for (const background of ['b', 'A']) {
      if (patLen < 2 && background === 'A') continue;
      for (const pos of positions) {
        if (pos >= cand) continue;
        const s = background.repeat(pos) + pat +
            background.repeat(subjLen - pos - patLen);
        checkIndexOf(s, pat, 0);
        if (pos > 0) checkIndexOf(s, pat, pos);
        checkIndexOf(s, pat, pos + 1);
        checkSplit(s, pat);
      }
    }
  }
}

// 2. A false positive directly followed by a match, at every offset, so that
//    some offset puts the match at the first candidate after the bailout.
for (const patLen of [7, 8, 16, 33]) {
  const pat = 'AB' + 'A'.repeat(patLen - 2);
  for (let k = 0; k < 100; k++) {
    const s = 'A'.repeat(k) + pat + 'c'.repeat(40);
    checkIndexOf(s, pat, 0);
    checkSplit(s, pat);
  }
}

// 3. Repeated matches after the first search bails out.
{
  const pat = 'A' + 'x'.repeat(10) + 'A';
  const s = ('A'.repeat(100) + pat).repeat(5) + 'A'.repeat(100);
  checkSplit(s, pat);
  assertEquals(6, s.split(pat).length);
}

// 4. Long subjects with pathological repetition.
{
  const bigA = 'a'.repeat(50000);
  const badPat = 'a'.repeat(200) + 'b' + 'a';
  assertEquals(-1, bigA.indexOf(badPat));
  const bigAFound = 'a'.repeat(49000) + badPat + 'a'.repeat(500);
  assertEquals(49000, bigAFound.indexOf(badPat));
  assertEquals(2, bigAFound.split(badPat).length);
}

// 5. Characters >= 0x80 in first, middle and last position.
for (const patLen of [2, 3, 7, 33]) {
  const pat = '\xff' + '\x80'.repeat(patLen - 2) + '\xfe';
  for (const cand of [15, 16, 33, 65, 66, 67, 129]) {
    const subjLen = patLen + cand - 1;
    checkIndexOf('\x7f'.repeat(subjLen), pat, 0);
    checkIndexOf('\xff'.repeat(subjLen), pat, 0);
    const s = '\xff'.repeat(cand - 1) + pat;
    checkIndexOf(s, pat, 0);
    checkSplit(s, pat);
  }
}

// 6. External and sliced external strings. The dense '#'s before the match
//    make the kernel run on the external string's data.
{
  const extSubj = createExternalizableString(
      'foo #'.repeat(200) + '#include<decalFragment>' + ' bar'.repeat(200));
  externalizeString(extSubj);
  const extPat = createExternalizableString('#include<decalFragment>');
  externalizeString(extPat);
  assertEquals(1000, extSubj.indexOf(extPat));
  assertTrue(extSubj.includes(extPat));
  assertEquals(2, extSubj.split(extPat).length);

  const sliced = extSubj.slice(10, extSubj.length - 10);
  assertEquals(990, sliced.indexOf(extPat));
  assertEquals(2, sliced.split(extPat).length);
}

// 7. Occurrences of the first pattern character without a match. The first
//    one is checked inline, before SimdSearchOneByte, and the second one is
//    too far from it to count as dense. If the third one is at most 256
//    characters after the second, a SIMD kernel covers the next 1024
//    candidates (if there are at least 64). An occurrence right after them
//    keeps the search dense, so a second kernel run covers the next 4096.
for (const patLen of [2, 8]) {
  const pat = 'A' + 'x'.repeat(patLen - 2) + 'Z';
  checkIndexOf('b'.repeat(3000), pat, 0);
  checkIndexOf('b'.repeat(1500) + 'A' + 'b'.repeat(1500), pat, 0);
  checkSplit(('b'.repeat(299) + 'A').repeat(10) + pat, pat);
  for (const distance of [1, 256, 257]) {
    const head = 'bbA' + 'b'.repeat(300) + 'A' + 'b'.repeat(distance - 1) + 'A';
    for (const cand of [63, 64, 65, 1023, 1024, 1025, 1088, 1089, 5121, 5122]) {
      let base = head + 'b'.repeat(cand + patLen - 1);
      if (cand >= 1025) {
        const extra = head.length + 1024;
        base = base.slice(0, extra) + 'A' + base.slice(extra + 1);
      }
      checkIndexOf(base, pat, 0);
      for (const offset of
               [1, 33, 64, 65, 1024, 1025, 1026, 5121, 5122, cand - 1, cand]) {
        if (offset > cand) continue;
        const at = head.length - 1 + offset;
        const s = base.slice(0, at) + pat + base.slice(at + patLen);
        checkIndexOf(s, pat, 0);
        checkIndexOf(s, pat, 3);
        checkSplit(s, pat);
      }
    }
  }
}
