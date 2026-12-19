// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-externalize-string --expose-gc --turbofan

// Each of the functions below returns a string with the contents of {s} in a
// specific representation, or undefined if {s} cannot be represented that
// way. All but {internalized} return a new string on every call.

function seq(s) {
  const r = Array.from(s).join('');
  // Empty and single-character strings are canonical.
  if (s.length < 2) return r;
  assertFalse(%IsInternalizedString(r));
  assertTrue(%IsInPlaceInternalizableString(r));
  return r;
}

function internalized(s) {
  const r = %ConstructInternalizedString(seq(s));
  assertTrue(%IsInternalizedString(r));
  return r;
}

const kMinIndirectLength = 13;

function cons(s) {
  if (s.length < kMinIndirectLength) return undefined;
  const r = %ConstructConsString(seq(s.slice(0, 5)), seq(s.slice(5)));
  assertFalse(%StringIsFlat(r));
  return r;
}

function sliced(s) {
  if (s.length < kMinIndirectLength) return undefined;
  // Include a non-zero trailing suffix after the slice to catch any over-read
  // past the slice length.
  return seq('_' + s + 'Z').slice(1, 1 + s.length);
}

function slicedOffset3(s) {
  if (s.length < kMinIndirectLength) return undefined;
  return seq('___' + s + 'Z').slice(3, 3 + s.length);
}

function slicedExternal(s) {
  if (s.length < kMinIndirectLength) return undefined;
  const parent = external('_' + s + 'Z');
  return parent.slice(1, 1 + s.length);
}

function slicedThinParent(s) {
  if (s.length < kMinIndirectLength) return undefined;
  const full = '_' + s + 'Z';
  internalized(full);
  const parent = seq(full);
  const slice = parent.slice(1, 1 + s.length);
  // Internalize {parent} into a ThinString in place.
  ({}[parent]);
  return slice;
}

function thin(s) {
  if (s.length < kMinIndirectLength) return undefined;
  const r = %ConstructThinString(seq(s));
  assertFalse(%IsInternalizedString(r));
  return r;
}

function shortThin(s) {
  if (s.length < 2) return undefined;
  internalized(s);
  const r = seq(s);
  // Internalize {r} into a ThinString in place.
  ({}[r]);
  return r;
}

function flatCons(s) {
  const r = cons(s);
  if (r === undefined) return undefined;
  %FlattenString(r);
  assertTrue(%StringIsFlat(r));
  return r;
}

function external(s) {
  if (s.length < 2) return undefined;
  const r = createExternalizableString(seq(s));
  externalizeString(r);
  return r;
}

function twoByte(s) {
  if (s.length < 2) return undefined;
  const r = createExternalizableTwoByteString(seq(s));
  assertFalse(isOneByteString(r));
  assertFalse(%IsInternalizedString(r));
  return r;
}

const representations = {
  internalized,
  seq,
  twoByte,
  cons,
  sliced,
  slicedOffset3,
  slicedExternal,
  slicedThinParent,
  thin,
  shortThin,
  flatCons,
  external,
};

// Lengths cover the chunk boundaries of the word-wise string comparison.
// Strings of equal length differ either in their first or their last
// character.
const values = [
  '',
  'a',
  'b',
  'ab',
  'ax',
  'abc',
  'abcd',
  'abcx',
  'xbcd',
  'abcde',
  'abcdx',
  'abcdefg',
  'abcdefgh',
  'abcdefgx',
  'xbcdefgh',
  'abcdefghi',
  'abcdefghx',
  'abcdefghijkl',
  'abcdefghijkx',
  'abcdefghijklm',
  'abcdefghijklx',
  'xbcdefghijklm',
  'abcdefghijklmn',
  'abcdefghijklmx',
  'abcdefghijklmno',
  'abcdefghijklmny',
  'abcdefghijklmnop',
  'abcdefghijklmnox',
  'abcdefghijklmnopq',
  'abcdefghijklmnopx',
  'abcdefghijklmnopqrstuvwxyz0123456',
  'abcdefghijklmnopqrstuvwxyz012345x',
  'xbcdefghijklmnopqrstuvwxyz0123456',
  // Two-byte strings.
  'ሴ',
  'aሴ',
  'abcሴ',
  'abcdሴ',
  'ሴbcde',
  'abcdefghሴ',
  'abcdefghijklሴ',
  'abcdefghijklስ',
  'ሴbcdefghijklm',
  'abcdefghijklmnopሴ',
];

// Not contained in any array below. Each has the same length as one of
// {values}.
const missing = [
  'c',
  'zz',
  'abz',
  'abcz',
  'zbcd',
  'abcdefgz',
  'zbcdefgh',
  'abcdefghijkz',
  'abcdefghijklz',
  'abcdefghijklmz',
  'abcdefghijklmnz',
  'abcdefghijklmnoz',
  'abcdefghijklmnopqrstuvwxyz012345z',
  'abcሶ',
  'abcdefghijklሶ',
];

const kNonStrings = [1, 3.5, {}, null, undefined, 10n, Symbol('abcd')];

// Returns an array which contains every one of {values} in the given
// representation where possible and as a sequential string otherwise.
function makeArray(make) {
  const arr = [...kNonStrings];
  for (const v of values) arr.push(make(v) ?? seq(v));
  return arr;
}

function makeHoleyArray(make) {
  const arr = makeArray(make);
  const holey = new Array(2 * arr.length);
  for (let i = 0; i < arr.length; i++) holey[2 * i + 1] = arr[i];
  return holey;
}

function referenceIndexOf(arr, target, fromIndex) {
  for (let i = fromIndex; i < arr.length; i++) {
    if (arr[i] === target) return i;
  }
  return -1;
}

function checkIndexOf(arr, target, fromIndex) {
  return fromIndex === undefined
    ? arr.indexOf(target)
    : arr.indexOf(target, fromIndex);
}

function checkIncludes(arr, target, fromIndex) {
  return fromIndex === undefined
    ? arr.includes(target)
    : arr.includes(target, fromIndex);
}

function assertSearch(arr, target, expectedIdx, fromIndex) {
  assertEquals(expectedIdx, checkIndexOf(arr, target, fromIndex));
  assertEquals(expectedIdx !== -1, checkIncludes(arr, target, fromIndex));
}

function runAll() {
  // Every search string representation against every element representation.
  for (const makeElement of Object.values(representations)) {
    const packed = makeArray(makeElement);
    const holey = makeHoleyArray(makeElement);
    for (const makeTarget of Object.values(representations)) {
      for (const v of values) {
        const target = makeTarget(v);
        if (target === undefined) continue;
        const expected = referenceIndexOf(packed, v, 0);
        assertTrue(expected >= kNonStrings.length);
        assertSearch(packed, target, expected);
        assertSearch(holey, target, 2 * expected + 1);
        // The search starts at or after the match.
        assertSearch(packed, target, expected, expected);
        assertSearch(packed, target, -1, expected + 1);
        assertSearch(packed, target, expected, expected - packed.length);
        assertSearch(packed, target, expected, -packed.length - 5);
        assertSearch(packed, target, -1, packed.length);
        assertSearch(packed, target, -1, packed.length + 5);
      }
      for (const v of missing) {
        const target = makeTarget(v);
        if (target === undefined) continue;
        assertSearch(packed, target, -1);
        assertSearch(holey, target, -1);
      }
    }
  }

  // The array contains the search string itself.
  for (const make of Object.values(representations)) {
    const arr = makeArray(make);
    for (let i = kNonStrings.length; i < arr.length; i++) {
      assertSearch(arr, arr[i], i);
    }
  }

  // Arrays without strings.
  const smis = [1, 2, 3, 4];
  const holeySmis = [1, , 3, 4];
  const doubles = [1.5, 2.5, 3.5];
  for (const make of Object.values(representations)) {
    for (const v of ['', 'ab', 'abcdefghijklmnop', 'abcdefghሴ']) {
      const target = make(v);
      if (target === undefined) continue;
      assertSearch([], target, -1);
      assertSearch(smis, target, -1);
      assertSearch(holeySmis, target, -1);
      assertSearch(doubles, target, -1);
      assertSearch(kNonStrings, target, -1);
    }
  }
}

// Keep the callers of the functions under test from inlining them.
%NeverOptimizeFunction(assertSearch);
%PrepareFunctionForOptimization(checkIndexOf);
%PrepareFunctionForOptimization(checkIncludes);
runAll();
runAll();
%OptimizeFunctionOnNextCall(checkIndexOf);
%OptimizeFunctionOnNextCall(checkIncludes);
runAll();
assertOptimized(checkIndexOf);
assertOptimized(checkIncludes);
gc();
runAll();
