// Flags: --expose-internals
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const {
  mergeFunctionRanges,
} = require('internal/test_runner/coverage_range_tree');

function range(startOffset, endOffset, count) {
  return { __proto__: null, startOffset, endOffset, count };
}

test('keeps a never-run nested block when the other process omits it', () => {
  // Process A entered the parent and never ran the inner block (count 0).
  // Process B never entered the parent, so V8 omitted the inner range
  // because its count equaled the parent.
  const neverRanInner = [
    range(0, 40, 1),
    range(10, 30, 1),
    range(15, 25, 0),
  ];
  const skippedParent = [
    range(0, 40, 1),
    range(10, 30, 0),
  ];
  const merged = mergeFunctionRanges(neverRanInner, skippedParent);
  const inner = merged.find((r) => r.startOffset === 15 && r.endOffset === 25);
  assert.ok(inner);
  assert.strictEqual(inner.count, 0);
});

test('sums innermost counts for nested blocks', () => {
  const a = [
    range(0, 40, 1),
    range(10, 20, 0),
  ];
  const b = [
    range(0, 40, 1),
    range(10, 20, 1),
  ];
  const merged = mergeFunctionRanges(a, b);
  assert.strictEqual(merged[0].count, 2);
  const inner = merged.find((r) => r.startOffset === 10 && r.endOffset === 20);
  assert.ok(inner);
  assert.strictEqual(inner.count, 1);
});

test('sorts unsorted nested siblings before merging', () => {
  const a = [
    range(0, 40, 1),
    range(20, 30, 0),
    range(5, 10, 1),
  ];
  const b = [
    range(0, 40, 1),
    range(5, 10, 0),
    range(20, 30, 1),
  ];
  const merged = mergeFunctionRanges(a, b);
  const first = merged.find((r) => r.startOffset === 5 && r.endOffset === 10);
  const second = merged.find((r) => r.startOffset === 20 && r.endOffset === 30);
  assert.ok(first);
  assert.ok(second);
  assert.strictEqual(first.count, 1);
  assert.strictEqual(second.count, 1);
});

test('does not throw when a sibling sits outside the parent range', () => {
  const a = [
    range(0, 10, 1),
    range(20, 30, 0),
  ];
  const b = [
    range(0, 10, 1),
    range(20, 30, 1),
  ];
  const merged = mergeFunctionRanges(a, b);
  assert.ok(Array.isArray(merged));
  assert.ok(merged.length > 0);
});

test('does not throw on partially overlapping ranges', () => {
  const a = [
    range(0, 20, 1),
    range(10, 25, 0),
  ];
  const b = [
    range(0, 20, 1),
    range(10, 25, 1),
  ];
  const merged = mergeFunctionRanges(a, b);
  assert.ok(Array.isArray(merged));
  assert.ok(merged.length > 0);
});
