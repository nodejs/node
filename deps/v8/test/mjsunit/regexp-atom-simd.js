// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-externalize-string
// Flags: --no-enable-experimental-regexp-engine

function escapeRegExp(s) {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}

function makeAtom(pattern, flags) {
  const re = new RegExp(escapeRegExp(pattern), flags);
  assertEquals('ATOM', %RegexpTypeTag(re));
  return re;
}

// The reference must not share code with the search under test.
function refIndexOf(s, p, from = 0) {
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

function refReplaceAll(subject, pattern, replacement) {
  let out = '';
  let from = 0;
  while (true) {
    const idx = refIndexOf(subject, pattern, from);
    if (idx === -1) break;
    out += subject.slice(from, idx) + replacement;
    from = idx + pattern.length;
  }
  return out + subject.slice(from);
}

// |makeSubject| returns the string each regexp operation runs on. It must
// equal |subject|.
function checkAtomReplace(subject, pattern, replacement = '[]',
                          makeSubject = () => subject) {
  const reGlobal = makeAtom(pattern, 'g');
  assertEquals(refReplaceAll(subject, pattern, replacement),
               makeSubject().replace(reGlobal, replacement));
  assertEquals(refReplaceAll(subject, pattern, ''),
               makeSubject().replace(reGlobal, ''));

  // Non-global replace and exec.
  const reSingle = makeAtom(pattern, '');
  const first = refIndexOf(subject, pattern);
  const expectedSingle = first === -1
      ? subject
      : subject.slice(0, first) + replacement +
            subject.slice(first + pattern.length);
  assertEquals(expectedSingle, makeSubject().replace(reSingle, replacement));
  const execRes = reSingle.exec(makeSubject());
  if (first === -1) {
    assertNull(execRes);
  } else {
    assertEquals(first, execRes.index);
    assertEquals(pattern, execRes[0]);
  }
}

// 1. Pattern lengths 1..33 (covers 1-char, 2-char, 3..18 unaligned word
//    verification, and >=19 memcmp verification).
//    Use varied characters so HasFewDifferentCharacters() keeps them ATOM.
function makePattern(patLen) {
  if (patLen === 1) return 'N';
  let mid = '';
  const alphabet = 'abcdefghijkmoprstuvwxyz0123456789';
  for (let i = 0; i < patLen - 2; i++) {
    mid += alphabet[i % alphabet.length];
  }
  return 'N' + mid + 'Q';
}

for (const patLen of [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19,
                      33]) {
  const pat = makePattern(patLen);
  for (const subjLen of [0, 1, 2, 15, 16, 17, 31, 32, 33, 64, 128, 129, 300,
                         4200]) {
    // No matches.
    checkAtomReplace('b'.repeat(subjLen), pat);
    // Dense matches (for 4200, more than one result vector holds).
    if (subjLen >= patLen) {
      let s = '';
      while (s.length + patLen <= subjLen) {
        s += pat + 'abNcdQef'.slice(0, Math.min(7, subjLen - s.length - patLen));
      }
      s += 'z'.repeat(Math.max(0, subjLen - s.length));
      checkAtomReplace(s, pat);
    }
  }
}

// 2. Overlapping patterns ("a", "aa", "aba", "ababa", etc.).
for (const pat of ['a', 'aa', 'aba', 'abca', 'abcab']) {
  for (const len of [0, 1, 2, 5, 15, 16, 17, 31, 32, 33, 64, 130, 500]) {
    checkAtomReplace('a'.repeat(len), pat);
    checkAtomReplace('abc'.repeat(Math.ceil(len / 3)).slice(0, len), pat);
  }
}

// 3. False positives (first and last character match, the middle differs).
//    Diverse middle chars keep the regexp ATOM.
//    At pattern stride they stay within the work budget.
for (const patLen of [7, 8, 17, 33, 65]) {
  const pat = makePattern(patLen);
  const fpUnit = 'N' + 'Z'.repeat(patLen - 2) + 'Q';
  const s = fpUnit.repeat(3) + pat + fpUnit.repeat(60) + pat +
      fpUnit.repeat(60) + pat + fpUnit.repeat(10);
  checkAtomReplace(s, pat);
}
//    Dense false positives exceed the budget and trigger the BMH bailout
//    mid-batch. In 'N'.repeat(patLen - 1) + 'Q'.repeat(k), the last k 'N's are
//    false positives. The pattern ends in 'QQQ', so 'NN' + pat adds two more
//    directly before a match. Vary the count so that for some count the
//    search bails out at the last one and BMH resumes at the match start.
for (const patLen of [7, 8, 17, 33, 65]) {
  const pat = makePattern(patLen - 2) + 'QQ';
  const fpUnit = 'N'.repeat(patLen - 1) + 'Q'.repeat(patLen - 1);
  for (let fpCount = 0; fpCount <= 40; fpCount++) {
    const rem = fpCount % (patLen - 1);
    const fps = fpUnit.repeat(Math.floor(fpCount / (patLen - 1))) +
        (rem > 0 ? 'N'.repeat(patLen - 1) + 'Q'.repeat(rem) : '');
    const s = pat + fps + 'NN' + pat + fpUnit.repeat(2) + pat;
    checkAtomReplace(s, pat);
  }
}

// 4. Multi-window sparse and dense matches (>100 matches, >10KB subjects).
{
  const pat = 'NQ_VQ';
  const sparse = 'b'.repeat(5000) + pat + 'b'.repeat(6000) + pat + 'b'.repeat(500);
  checkAtomReplace(sparse, pat);

  const dense = ('xyNzQ_' + pat + '_1234567890').repeat(120);
  checkAtomReplace(dense, pat);
  // Also test callable replacer (GlobalExecRunner path).
  const re = makeAtom(pat, 'g');
  let count = 0;
  const res = dense.replace(re, (m, off) => {
    count++;
    return '[' + off + ']';
  });
  assertEquals(120, count);
  assertTrue(res.includes('[6]'));
}

// 5. High-bit Latin1 characters (>= 0x80) and two-byte subjects/patterns.
{
  const latin1Pat = '\xff\x80\xfe';
  const latin1Subj = ('\x7f\xff' + latin1Pat + '\x80').repeat(60);
  checkAtomReplace(latin1Subj, latin1Pat);

  // Two-byte subject with one-byte pattern and vice versa.
  const twoByteSubj = ('\u1234abc' + 'NQ_VQ' + 'def').repeat(60);
  checkAtomReplace(twoByteSubj, 'NQ_VQ');
  checkAtomReplace(twoByteSubj, 'a');
  checkAtomReplace(twoByteSubj, '\u1234');
  checkAtomReplace('abcNQ_VQdef'.repeat(20), '\u1234');
}

// 6. External, sliced, and cons strings.
{
  const base = ('foo_d1_bar_NQ_VQ_baz_').repeat(120);
  const ext = createExternalizableString(base);
  externalizeString(ext);
  assertTrue(isOneByteString(ext));
  checkAtomReplace(ext, 'd1');
  checkAtomReplace(ext, 'NQ_VQ');
  checkAtomReplace(ext, '_');

  const sliced = %ConstructSlicedString(ext, 13);
  checkAtomReplace(sliced, 'd1');
  checkAtomReplace(sliced, 'NQ_VQ');
  checkAtomReplace(sliced, '_');

  // Regexp operations flatten a cons string in place, so each one gets a
  // fresh one.
  const makeCons = () => {
    const cons = %ConstructConsString(base.slice(0, 1200), base.slice(1200));
    assertFalse(%StringIsFlat(cons));
    return cons;
  };
  checkAtomReplace(base, 'd1', '[]', makeCons);
  checkAtomReplace(base, 'NQ_VQ', '[]', makeCons);
}

// 7. Sticky, ignoreCase, and empty pattern (non-ATOM paths, verify no
//    regressions).
{
  const reSticky = /d1/y;
  reSticky.lastIndex = 4;
  const m = reSticky.exec('xxxxd1yyyy');
  assertNotNull(m);
  assertEquals(4, m.index);
  assertEquals(6, reSticky.lastIndex);
  assertNull(reSticky.exec('xxxxd1yyyy'));
  assertEquals(0, reSticky.lastIndex);

  assertEquals('-a-b-c-', 'abc'.replace(/(?:)/g, '-'));
  assertEquals('foo[]bar[]', 'fooNQ_VQbarnq_vq'.replace(/nq_vq/gi, '[]'));
}
