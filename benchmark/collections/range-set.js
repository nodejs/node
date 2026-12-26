'use strict';

// Compares RangeSet and BigIntRangeSet with a Set that holds every integer.
// `size` ranges of 10 integers are spread out so that about a third of them
// touch or overlap another. add adds the ranges to an empty set, has looks up
// single integers, add-delete adds a range and removes another one, and gaps
// finds what is missing from a range of 100 integers.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Set', 'RangeSet', 'BigIntRangeSet'],
  op: ['add', 'has', 'add-delete', 'gaps'],
  size: [1024, 65536],
  n: [1e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

const kLength = 10;

// A deterministic xorshift generator that returns integers in [0, n).
function makeRandom() {
  let seed = 2463534242;
  return (n) => {
    seed ^= seed << 13;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    return (seed >>> 0) % n;
  };
}

function main({ impl, op, size, n }) {
  const {
    BigIntRangeSet,
    RangeSet,
  } = require('node:collections/range');
  const random = makeRandom();
  const span = size * 50;
  const convert = impl === 'BigIntRangeSet' ? BigInt : Number;
  const length = convert(kLength);
  const window = convert(100);
  const starts = [];
  for (let i = 0; i < Math.max(size, n); i++) {
    starts.push(convert(random(span)));
  }
  let result = 0;
  let set;
  if (impl === 'Set') {
    const addRange = (start) => {
      for (let i = start; i < start + kLength; i++) set.add(i);
    };
    set = new Set();
    if (op === 'add') {
      bench.start();
      for (let i = 0; i < n; i++) {
        if (i % size === 0) set = new Set();
        addRange(starts[i]);
      }
      bench.end(n);
      result = set.size;
    } else {
      for (let i = 0; i < size; i++) addRange(starts[i]);
      bench.start();
      for (let i = 0; i < n; i++) {
        const start = starts[n - 1 - i];
        if (op === 'has') {
          if (set.has(start)) result++;
        } else if (op === 'add-delete') {
          addRange(start);
          const other = starts[i];
          for (let j = other; j < other + kLength; j++) set.delete(j);
        } else {
          let gap = false;
          for (let j = start; j < start + window; j++) {
            const missing = !set.has(j);
            if (missing && !gap) result++;
            gap = missing;
          }
        }
      }
      bench.end(n);
    }
  } else {
    const Class = impl === 'RangeSet' ? RangeSet : BigIntRangeSet;
    set = new Class();
    if (op === 'add') {
      bench.start();
      for (let i = 0; i < n; i++) {
        if (i % size === 0) set = new Class();
        set.addRange(starts[i], starts[i] + length);
      }
      bench.end(n);
      result = set.size;
    } else {
      for (let i = 0; i < size; i++) {
        set.addRange(starts[i], starts[i] + length);
      }
      bench.start();
      for (let i = 0; i < n; i++) {
        const start = starts[n - 1 - i];
        if (op === 'has') {
          if (set.has(start)) result++;
        } else if (op === 'add-delete') {
          set.addRange(start, start + length);
          set.deleteRange(starts[i], starts[i] + length);
        } else {
          for (const gap of set.gaps(start, start + window)) {
            if (gap !== undefined) result++;
          }
        }
      }
      bench.end(n);
    }
  }
  assert.ok(result >= 0);
}
