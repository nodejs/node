// Flags: --experimental-collections --no-warnings
'use strict';

require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

const {
  PersistentList,
  PersistentListBuilder,
} = require('node:collections/persistent');

function range(length, start = 0) {
  return Array.from({ length }, (_, i) => start + i);
}

// Checks every way to read a list against an array.
function check(list, array) {
  assert.strictEqual(list.size, array.length);
  assert.deepStrictEqual(list.toArray(), array);
  assert.deepStrictEqual([...list], array);
  for (let i = -1; i <= array.length; i++) {
    assert.strictEqual(list.at(i), array.at(i));
  }
}

{
  // Empty list.
  const list = new PersistentList();
  check(list, []);
  check(new PersistentList(null), []);
  check(PersistentList.from([]), []);
  assert.strictEqual(list.slice(), list);
  assert.strictEqual(list.splice(0, 5), list);
  assert.strictEqual(list.concat([]), list);
  assert.strictEqual(list.asMutable().freeze(), list);
  check(list.push(1), [1]);
  check(list, []);
  assert.throws(() => list.set(0, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new PersistentList(5), TypeError);
}

{
  // Lists of sizes around those at which the tree gets higher.
  for (const size of [1, 31, 32, 33, 63, 64, 65, 1023, 1024, 1025, 1055, 1056,
                      1057, 32800, 32801]) {
    const array = range(size);
    const list = PersistentList.from(array);
    assert.deepStrictEqual(list.toArray(), array);
    assert.strictEqual(list.at(-1), size - 1);
    assert.strictEqual(list.push('x').at(size), 'x');
    assert.strictEqual(list.push('x').at(size - 1), size - 1);
    const middle = size >> 1;
    assert.deepStrictEqual(list.splice(middle, 0, 'x').toArray(),
                           array.toSpliced(middle, 0, 'x'));
    assert.deepStrictEqual(list.splice(middle, 1).toArray(),
                           array.toSpliced(middle, 1));
    assert.deepStrictEqual(list.slice(0, -1).toArray(), array.slice(0, -1));
    assert.deepStrictEqual(list.slice(1).toArray(), array.slice(1));
    assert.deepStrictEqual(list.concat(list).toArray(), array.concat(array));
    assert.deepStrictEqual(list.toArray(), array);
  }

  let pushed = new PersistentList();
  const versions = [];
  for (let i = 0; i < 2200; i++) {
    versions.push(pushed);
    pushed = pushed.push(i);
  }
  check(pushed, range(2200));
  for (const i of [0, 1, 31, 32, 33, 1024, 1056, 1057, 2199]) {
    check(versions[i], range(i));
  }
  // Down to nothing again.
  for (let i = 2199; i >= 0; i--) {
    pushed = pushed.slice(0, -1);
    assert.strictEqual(pushed.size, i);
    assert.strictEqual(pushed.at(-1), i === 0 ? undefined : i - 1);
  }
}

{
  // The same list is returned when nothing changes.
  const list = PersistentList.from([NaN, 0, ...range(100)]);
  assert.strictEqual(list.set(0, NaN), list);
  assert.notStrictEqual(list.set(1, -0), list);
  assert.ok(Object.is(list.set(1, -0).at(1), -0));
  assert.strictEqual(list.set(50, 48), list);
  assert.strictEqual(list.slice(0), list);
  assert.strictEqual(list.slice(-1000, 1000), list);
  assert.strictEqual(list.splice(5, 0), list);
  assert.strictEqual(list.splice(1000), list);
  assert.strictEqual(list.splice(), list);
  assert.strictEqual(list.concat(new Set()), list);
  assert.strictEqual(list.withMutations(() => {}), list);
  assert.strictEqual(list.withMutations((b) => b.set(0, NaN).splice(3, 0)),
                     list);
}

{
  // Positions are converted as for an array.
  const array = range(70);
  const list = PersistentList.from(array);
  const positions = [undefined, null, 0, -0, 1, 33, 69, 70, 71, -1, -40, -70, -71,
                     Infinity, -Infinity, NaN, 1.7, -1.7, '3', 'a'];
  for (const a of positions) {
    assert.strictEqual(list.at(a), array.at(a));
    assert.deepStrictEqual(list.slice(a).toArray(), array.slice(a));
    assert.deepStrictEqual(list.splice(a).toArray(), array.toSpliced(a));
    for (const b of positions) {
      assert.deepStrictEqual(list.slice(a, b).toArray(), array.slice(a, b));
      assert.deepStrictEqual(list.splice(a, b, 'x').toArray(),
                             array.toSpliced(a, b, 'x'));
      assert.deepStrictEqual(
        list.asMutable().splice(a, b, 'x').freeze().toArray(),
        array.toSpliced(a, b, 'x'));
    }
  }
  assert.deepStrictEqual(list.asMutable().splice(5).freeze().toArray(),
                         array.slice(0, 5));
  assert.strictEqual(list.set(-1, 'x').at(69), 'x');
  assert.strictEqual(list.set(-70, 'x').at(0), 'x');
  for (const index of [70, -71, Infinity, -Infinity]) {
    assert.throws(() => list.set(index, 1), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => list.asMutable().set(index, 1),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
}

{
  // Iteration.
  const array = range(1100).map((i) => `item${i}`);
  const list = PersistentList.from(new Set(array));
  assert.deepStrictEqual([...list.keys()], range(1100));
  assert.deepStrictEqual([...list.values()], array);
  assert.deepStrictEqual([...list.entries()], [...array.entries()]);
  assert.strictEqual(PersistentList.prototype[Symbol.iterator],
                     PersistentList.prototype.values);
  const thisArg = {};
  const calls = [];
  list.forEach(function(item, index, object) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(object, list);
    calls.push([index, item]);
  }, thisArg);
  assert.deepStrictEqual(calls, [...array.entries()]);
  assert.throws(() => list.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => list.withMutations(), { code: 'ERR_INVALID_ARG_TYPE' });
  const iterator = PersistentList.from([1]).values();
  assert.deepStrictEqual(iterator.next(), { value: 1, done: false });
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object PersistentList Iterator]');
  // Items that are undefined are items.
  check(PersistentList.from([undefined, undefined]), [undefined, undefined]);
}

{
  // Builders.
  const builder = new PersistentListBuilder();
  assert.strictEqual(builder.size, 0);
  assert.strictEqual(builder.push('a'), builder);
  assert.strictEqual(builder.set(0, 'b'), builder);
  assert.strictEqual(builder.splice(1, 0, 'c'), builder);
  assert.strictEqual(builder.at(-1), 'c');
  assert.strictEqual(builder.at(2), undefined);
  const first = builder.freeze();
  assert.strictEqual(builder.freeze(), first);
  // Changes do not reach lists that the builder has returned or started from,
  // whether they are in the last leaf or in the tree.
  for (const size of [5, 32, 33, 2000]) {
    const array = range(size);
    const list = PersistentList.from(array);
    const b = list.asMutable();
    const expected = [...array];
    const frozen = [];
    for (let i = 0; i < 300; i++) {
      const index = (i * 7919) % expected.length;
      if (i % 3 === 0) {
        b.push(-i);
        expected.push(-i);
      }
      if (i % 50 === 7) {
        b.splice(index, 1, 'x', 'y');
        expected.splice(index, 1, 'x', 'y');
      }
      b.set(index, `set${i}`);
      expected[index] = `set${i}`;
      if (i % 20 === 0) frozen.push([b.freeze(), [...expected]]);
    }
    for (const [version, items] of frozen) check(version, items);
    check(b.freeze(), expected);
    check(list, array);
  }
  check(first, ['b', 'c']);
}

{
  // Random changes, compared with the same ones to an array.
  let state = 1;
  const random = (n) => {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % n;
  };
  let next = 0;
  for (const maxSize of [40, 400, 3000]) {
    for (let run = 0; run < 12; run++) {
      let array = range(random(maxSize), 1e6);
      let list = PersistentList.from(array);
      const versions = [];
      for (let step = 0; step < 150; step++) {
        versions.push([list, array]);
        const start = random(array.length + 1);
        switch (random(6)) {
          case 0:
            list = list.push(next);
            array = [...array, next++];
            break;
          case 1:
            if (start < array.length) {
              list = list.set(start, next);
              array = array.with(start, next++);
            }
            break;
          case 2: {
            const count = random(3);
            list = list.splice(start, count, next);
            array = array.toSpliced(start, count, next++);
            break;
          }
          case 3: {
            const count = random(100);
            const items = range(random(100), next);
            next += items.length;
            list = list.splice(start, count, ...items);
            array = array.toSpliced(start, count, ...items);
            break;
          }
          case 4: {
            // Mostly a few items at both ends.
            const from = random(10) === 0 ? start : random(40);
            const to = -random(40) || undefined;
            list = list.slice(from, to);
            array = array.slice(from, to);
            break;
          }
          default: {
            if (array.length > 2 * maxSize) break;
            const [other, items] = versions[random(versions.length)];
            if (random(2) === 0) {
              list = list.concat(other);
              array = array.concat(items);
            } else {
              list = other.concat(list);
              array = items.concat(array);
            }
          }
        }
        if (array.length > 0) {
          const index = random(array.length);
          assert.strictEqual(list.at(index), array[index]);
        }
        if (step % 10 === 0) assert.deepStrictEqual(list.toArray(), array);
      }
      for (const [version, items] of versions) {
        assert.deepStrictEqual(version.toArray(), items);
      }
      check(list, array);
    }
  }
}

{
  // Concatenation shares structure, so very large lists can be created.
  let list = PersistentList.from(range(17));
  while (list.size * 17 < 2 ** 30) {
    const part = list;
    for (let i = 1; i < 17; i++) list = list.concat(part);
  }
  assert.strictEqual(list.size, 17 ** 7);
  for (let i = 0; i < 1000; i++) {
    const index = (i * 123456789) % list.size;
    assert.strictEqual(list.at(index), index % 17);
  }
  const changed = list.splice(3e8, 0, 'x');
  assert.strictEqual(changed.at(3e8), 'x');
  assert.strictEqual(changed.at(3e8 + 1), 3e8 % 17);
  assert.strictEqual(changed.at(-1), 16);
  assert.match(inspect(list), /^PersistentList\(410338673\) \[\n/);
  assert.match(inspect(list), /\.\.\. 410338573 more items\n\]$/);
  assert.throws(() => list.concat(list).concat(list),
                { code: 'ERR_OUT_OF_RANGE' });
}

{
  // Inspection.
  const list = PersistentList.from([1, { a: 1 }]);
  assert.strictEqual(inspect(list), 'PersistentList(2) [ 1, { a: 1 } ]');
  assert.strictEqual(inspect(list.asMutable()),
                     'PersistentListBuilder(2) [ 1, { a: 1 } ]');
  assert.strictEqual(inspect({ a: { b: list } }, { depth: 1 }),
                     '{ a: { b: [PersistentList] } }');
  assert.strictEqual(inspect(list, { maxArrayLength: 1 }),
                     'PersistentList(2) [ 1, ... 1 more item ]');
  assert.strictEqual(inspect(list, { maxArrayLength: 0 }),
                     'PersistentList(2) [ ... 2 more items ]');
  assert.strictEqual(inspect(list, { maxArrayLength: null }),
                     'PersistentList(2) [ 1, { a: 1 } ]');
  assert.strictEqual(Object.prototype.toString.call(list),
                     '[object PersistentList]');
  assert.strictEqual(Object.prototype.toString.call(list.asMutable()),
                     '[object PersistentListBuilder]');
}
