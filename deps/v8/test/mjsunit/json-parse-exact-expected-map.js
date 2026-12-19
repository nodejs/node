// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Shorter JSON objects following a longer sibling should start from the
// canonical ObjectLiteralMapFromCache(N) map (matching object literals)
// rather than rewinding the longer sibling's map with unused in-object slots.
(function TestShorterPrefixObjectUsesCanonicalMap() {
  const parsed = JSON.parse(
      '[{"a":1,"b":2,"c":3},{"a":1,"b":2},{"a":1,"b":2}]');
  const literal = {a: 1, b: 2};
  const standalone = JSON.parse('{"a":1,"b":2}');
  assertTrue(%HaveSameMap(parsed[1], literal));
  assertTrue(%HaveSameMap(parsed[1], standalone));
  assertTrue(%HaveSameMap(parsed[1], parsed[2]));
})();

// Promote the 3-property map to kJsonFast first so early-`}` fallback from
// ParseFastJsonObjectProperties to JSDataObjectBuilder is also covered.
(function TestShorterPrefixAfterFastMapUsesCanonicalMap() {
  const parsed = JSON.parse(
      '[{"a":1,"b":2,"c":3},{"a":1,"b":2,"c":3},{"a":1,"b":2},{"a":1,"b":2}]');
  const literal = {a: 1, b: 2};
  assertTrue(%HaveSameMap(parsed[0], parsed[1]));
  assertTrue(%HaveSameMap(parsed[2], literal));
  assertTrue(%HaveSameMap(parsed[2], parsed[3]));
})();

(function TestShorterDivergingObjectUsesCanonicalMap() {
  const parsed = JSON.parse(
      '[{"a":1,"b":2,"c":3},{"a":1,"x":2},{"a":1,"x":2}]');
  const literal = {a: 1, x: 2};
  assertTrue(%HaveSameMap(parsed[1], literal));
  assertTrue(%HaveSameMap(parsed[1], parsed[2]));
})();

(function TestSameLengthDivergingObjectUsesCanonicalMap() {
  const parsed = JSON.parse(
      '[{"a":1,"b":2,"c":3},{"a":1,"b":2,"d":4}]');
  const literal = {a: 1, b: 2, d: 4};
  assertTrue(%HaveSameMap(parsed[1], literal));
})();

// A sibling with duplicate keys starts from ObjectLiteralMapFromCache(N+x) and
// has unused in-object slots; following non-duplicate siblings should still
// get the canonical N-slot map via both TryBuildFastObject and the builder.
(function TestDuplicateKeySiblingDoesNotLeakUnusedSlots() {
  const parsed = JSON.parse(
      '[{"a":1,"b":2,"a":3},{"a":1,"b":2},{"a":1,"b":2}]');
  const literal = {a: 1, b: 2};
  assertFalse(%HaveSameMap(parsed[0], literal));
  assertTrue(%HaveSameMap(parsed[1], literal));
  assertTrue(%HaveSameMap(parsed[1], parsed[2]));

  const withGen = JSON.parse('[{"a":1,"b":2,"a":3},{"a":1,"b":"str"}]');
  assertTrue(%HaveSameMap(withGen[1], {a: 1, b: 'str'}));
})();

// `{}` (4 in-object slack slots) and dictionary maps (>127 properties) should
// not leak their map into a following 0-named-property object with elements.
(function TestEmptyAndDictionarySiblingBeforeIndexedObject() {
  const afterEmpty = JSON.parse('[{},{"0":1}]');
  const standalone = JSON.parse('{"0":1}');
  assertTrue(%HaveSameMap(afterEmpty[1], standalone));

  const big = {};
  for (let i = 0; i < 130; i++) big['k' + i] = i;
  const afterDict = JSON.parse('[' + JSON.stringify(big) + ',{"0":1}]');
  assertTrue(%HaveSameMap(afterDict[1], standalone));
})();
