// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc

// Exercises JSDataObjectBuilder::TryBuildFastObject across homogeneous object
// arrays with Smi, Double (including Smi-in-Double folded mutable HeapNumbers),
// FieldType::Class / Any, representation/FieldType bailouts, dictionary-element
// map guards, and AllocateAndInitialiseFastObject under 3-parameter reviver
// source snapshotting (`kNormalHeapNumbers`).
(function TestTryBuildFastObjectHomogeneousArrays() {
  // Build raw JSON without pre-evaluating matching JS object literals so
  // `ObjectLiteralMapFromCache` transitions are NOT pre-generalized before
  // `JSON.parse` runs.
  const rows = [
    // Elements 0..1 create
    // `{smi_field: Smi, double_field: Double, obj_field: Class}` and promote
    // its DescriptorArray from `kUnknown` to `kJsonFast`:
    [1, 1.5, 1],
    [2, 2.5, 2],
    // Elements 2..3 hit `TryBuildFastObject` with Smi-in-Double values:
    [3, 10, 3],
    [4, 20, 4],
    // Element 4 triggers `!Object::FitsRepresentation` (`5.5` in `Smi` field),
    // reconfiguring `smi_field` to `Double` while keeping `double_field` as
    // `Double` (`30.5`); element 5 promotes the new DescriptorArray to
    // `kJsonFast`:
    [5.5, 30.5, 5],
    [6, 40, 6],
    // Element 6 triggers `!FieldType::NowContains` (`null` in `Class` field),
    // generalizing `obj_field` in-place to `Any`; element 7 resumes the fast
    // path on the same map:
    [7, 50, null],
    [8, 60.25, 7],
  ];
  const raw = '[' +
      rows.map(([s, d, k]) => {
            const o = k === null ? 'null' : `{"nested_id":${k}}`;
            return `{"smi_field":${s},"double_field":${d},"obj_field":${o}}`;
          })
          .join(',') +
      ']';

  const parsed = JSON.parse(raw);
  assertEquals(8, parsed.length);

  // Check maps before property loads migrate deprecated elements 0..3:
  assertTrue(%HaveSameMap(parsed[0], parsed[2]));
  assertTrue(%HaveSameMap(parsed[2], parsed[3]));
  assertFalse(%HaveSameMap(parsed[3], parsed[4]));
  assertTrue(%HaveSameMap(parsed[4], parsed[5]));
  assertTrue(%HaveSameMap(parsed[5], parsed[6]));
  assertTrue(%HaveSameMap(parsed[6], parsed[7]));

  assertEquals(1.5, parsed[0].double_field);
  assertEquals(10, parsed[2].double_field);
  assertEquals(5.5, parsed[4].smi_field);
  assertNull(parsed[6].obj_field);
  assertEquals(7, parsed[7].obj_field.nested_id);

  // Mutating a folded mutable HeapNumber must not alias any other object.
  parsed[2].double_field = 999.5;
  assertEquals(20, parsed[3].double_field);
  gc();
})();

(function TestTryBuildFastObjectDictionaryElementsGuard() {
  // Feedback map with `DICTIONARY_ELEMENTS` (promoted to `kJsonFast` across
  // elements 0..1) followed by an element-free object on element 2 must bail
  // out of `TryBuildFastObject` via
  // `!IsFastElementsKind(map->elements_kind())`.
  const dictElemJson = '[' +
      '{"0":1,"999999":2,"named_prop":3},' +
      '{"0":4,"999999":5,"named_prop":6},' +
      '{"named_prop":7}' +
      ']';
  const dictParsed = JSON.parse(dictElemJson);
  assertTrue(%HasFastProperties(dictParsed[0]));
  assertTrue(%HaveSameMap(dictParsed[0], dictParsed[1]));
  assertFalse(%HaveSameMap(dictParsed[1], dictParsed[2]));
  assertEquals(2, dictParsed[0][999999]);
  assertEquals(6, dictParsed[1].named_prop);
  assertEquals(7, dictParsed[2].named_prop);
  assertEquals(undefined, dictParsed[2][0]);
  gc();
})();

(function TestAllocateFastObjectReviverSourceSnapshot() {
  // A 3-parameter reviver sets `should_track_json_source = true`, exercising
  // `AllocateAndInitialiseFastObject` with `kNormalHeapNumbers` via
  // `JSDataObjectBuilder::BuildFromIterator`: mutating a double field in an
  // earlier step must invalidate `ctx.source` rather than mutating the
  // snapshotted HeapNumber in place.
  const sources = [];
  const jsonWithDoubles =
      '[{"x":1.25,"y":2.5},{"x":3.75,"y":4},{"x":5,"y":6.125}]';
  const revived = JSON.parse(jsonWithDoubles, function(key, val, ctx) {
    // Bottom-up reviver traversal visits element '0' on the enclosing array
    // (`this`) after reviving `this[0]`'s properties, but before visiting
    // `this[1]` (`revived[1]`), mutating `this[1].x` ahead of its `'x'` step.
    if (key === '0') {
      this[1].x = 777.5;
    }
    if (key === 'x') {
      sources.push(ctx.source);
    }
    return val;
  });
  assertEquals(777.5, revived[1].x);
  assertEquals(['1.25', undefined, '5'], sources);
  gc();
})();
