// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');
const { setFlagsFromString } = require('node:v8');
const { runInNewContext } = require('node:vm');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/sortedmap is an experimental feature and might change at ' +
  'any time');

const { SortedMap, SortedSet } = require('node:collections/sortedmap');

assert.throws(() => require('collections/sortedmap'),
              { code: 'MODULE_NOT_FOUND' });

// A deterministic pseudo-random number generator.
let seed = 12345;
function random(n) {
  seed = (seed * 1103515245 + 12345) & 0x7fffffff;
  return seed % n;
}

const numeric = (a, b) => a - b;

// A naive sorted map: a sorted array of keys and a Map of values.
class Model {
  constructor(compare) {
    this.compare = compare;
    this.keys = [];
    this.map = new Map();
  }
  #search(key) {
    let lo = 0;
    let hi = this.keys.length;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (this.compare(this.keys[mid], key) < 0) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  }
  set(key, value) {
    const i = this.#search(key);
    if (this.keys[i] !== key) this.keys.splice(i, 0, key);
    this.map.set(key, value);
  }
  delete(key) {
    const i = this.#search(key);
    if (this.keys[i] !== key) return false;
    this.keys.splice(i, 1);
    this.map.delete(key);
    return true;
  }
  rank(key) { return this.#search(key); }
  between(low, high, bounds) {
    return this.keys.filter((key) =>
      (low === undefined ||
       (bounds[0] === '[' ? this.compare(key, low) >= 0 :
         this.compare(key, low) > 0)) &&
      (high === undefined ||
       (bounds[1] === ']' ? this.compare(key, high) <= 0 :
         this.compare(key, high) < 0)));
  }
  floor(key) { return this.keys.findLast((k) => this.compare(k, key) <= 0); }
  lower(key) { return this.keys.findLast((k) => this.compare(k, key) < 0); }
  ceiling(key) { return this.keys.find((k) => this.compare(k, key) >= 0); }
  higher(key) { return this.keys.find((k) => this.compare(k, key) > 0); }
}

function checkAgainstModel(map, model, isMap, probes) {
  const entry = (key) => (key === undefined ? undefined :
    (isMap ? [key, model.map.get(key)] : key));
  assert.strictEqual(map.size, model.keys.length);
  assert.deepStrictEqual([...map.keys()], model.keys);
  if (isMap) {
    assert.deepStrictEqual([...map.values()],
                           model.keys.map((k) => model.map.get(k)));
  }
  assert.deepStrictEqual(map.first(), entry(model.keys[0]));
  assert.deepStrictEqual(map.last(), entry(model.keys.at(-1)));
  for (let i = 0; i < model.keys.length; i += 1 + random(50)) {
    assert.deepStrictEqual(map.at(i), entry(model.keys[i]));
    assert.deepStrictEqual(map.at(i - model.keys.length),
                           entry(model.keys[i]));
    assert.strictEqual(map.rank(model.keys[i]), i);
  }
  assert.strictEqual(map.at(model.keys.length), undefined);
  assert.strictEqual(map.at(-model.keys.length - 1), undefined);
  for (const probe of probes) {
    assert.strictEqual(map.rank(probe), model.rank(probe));
    assert.deepStrictEqual(map.floor(probe), entry(model.floor(probe)));
    assert.deepStrictEqual(map.lower(probe), entry(model.lower(probe)));
    assert.deepStrictEqual(map.ceiling(probe), entry(model.ceiling(probe)));
    assert.deepStrictEqual(map.higher(probe), entry(model.higher(probe)));
  }
  for (let i = 0; i < 20; i++) {
    const bounds = ['[)', '[]', '()', '(]'][random(4)];
    const a = random(3) === 0 ? undefined : probes[random(probes.length)];
    const b = random(3) === 0 ? undefined : probes[random(probes.length)];
    const expected = model.between(a, b, bounds);
    const keysBetween = isMap ? map.keysBetween : map.valuesBetween;
    assert.deepStrictEqual([...keysBetween.call(map, a, b, { bounds })],
                           expected);
    assert.deepStrictEqual(
      [...keysBetween.call(map, a, b, { bounds, order: 'descending' })],
      expected.reverse());
  }
}

// Randomized test against the model, with the default ordering of numbers
// and strings, and with a custom comparator, for both classes, at sizes that
// make trees of several levels.
for (const [name, makeKey, compare, options] of [
  ['numbers', (i) => i, numeric, undefined],
  ['fractions', (i) => i / 7 - 100, numeric, undefined],
  ['strings', (i) => `k${i}`, (a, b) => (a < b ? -1 : a > b ? 1 : 0),
   undefined],
  ['descending', (i) => i, (a, b) => b - a, { compare: (a, b) => b - a }],
]) {
  for (const Class of [SortedMap, SortedSet]) {
    const isMap = Class === SortedMap;
    for (const range of name === 'numbers' ? [100, 3000, 20000] : [3000]) {
      const map = new Class(undefined, options);
      const model = new Model(compare);
      const probes = [];
      for (let i = 0; i < 20; i++) probes.push(makeKey(random(range + 2) - 1));
      for (let step = 0; step < range * 4; step++) {
        const key = makeKey(random(range));
        const op = random(10);
        if (op < 6) {
          if (isMap) {
            assert.strictEqual(map.set(key, step), map);
          } else {
            assert.strictEqual(map.add(key), map);
          }
          model.set(key, step);
        } else if (op < 9) {
          assert.strictEqual(map.delete(key), model.delete(key),
                             `${name} ${step}`);
        } else {
          assert.strictEqual(map.has(key), model.map.has(key));
          if (isMap) assert.strictEqual(map.get(key), model.map.get(key));
        }
        if (step % (range >> 1) === 0) {
          checkAgainstModel(map, model, isMap, probes);
        }
      }
      checkAgainstModel(map, model, isMap, probes);

      // deleteBetween()
      for (let i = 0; i < 5; i++) {
        const bounds = ['[)', '[]', '()', '(]'][random(4)];
        const a = probes[random(probes.length)];
        const b = random(4) === 0 ? undefined : probes[random(probes.length)];
        const doomed = model.between(a, b, bounds);
        assert.strictEqual(map.deleteBetween(a, b, { bounds }), doomed.length);
        for (const key of doomed) model.delete(key);
        checkAgainstModel(map, model, isMap, probes);
      }

      // Removing everything, in random order, shrinks the tree back down.
      const remaining = [...model.keys];
      while (remaining.length > 0) {
        const key = remaining.splice(random(remaining.length), 1)[0];
        assert.strictEqual(map.delete(key), true);
        model.delete(key);
        if (remaining.length % 997 === 0) {
          checkAgainstModel(map, model, isMap, probes);
        }
      }
      assert.strictEqual(map.size, 0);
      assert.deepStrictEqual([...map], []);
    }
  }
}

{
  // Sequential inserts fill the nodes, and the tree stays correct when keys
  // are then removed from the front, the back and the middle.
  const map = new SortedMap();
  const n = 150000;
  for (let i = 0; i < n; i++) map.set(i, -i);
  assert.strictEqual(map.size, n);
  assert.strictEqual(map.rank(n - 1), n - 1);
  assert.deepStrictEqual(map.at(-1), [n - 1, -(n - 1)]);
  assert.strictEqual(map.deleteBetween(0, 1000), 1000);
  assert.strictEqual(map.deleteBetween(n - 1000, undefined), 1000);
  assert.strictEqual(map.deleteBetween(50000, 100000, { bounds: '[]' }),
                     50001);
  assert.strictEqual(map.size, n - 52001);
  assert.deepStrictEqual(map.first(), [1000, -1000]);
  assert.deepStrictEqual(map.last(), [n - 1001, -(n - 1001)]);
  assert.deepStrictEqual(map.floor(75000), [49999, -49999]);
  assert.deepStrictEqual(map.ceiling(75000), [100001, -100001]);
  assert.strictEqual(map.rank(100001), 49999 - 1000 + 1);
  let expected = 1000;
  for (const [key, value] of map) {
    assert.strictEqual(key, expected);
    assert.strictEqual(value, -expected);
    expected = expected === 49999 ? 100001 : expected + 1;
  }
  assert.strictEqual(expected, n - 1000);
  // Descending inserts.
  const set = new SortedSet();
  for (let i = n; i > 0; i--) set.add(i);
  assert.strictEqual(set.size, n);
  assert.strictEqual(set.at(0), 1);
  assert.strictEqual(set.at(-1), n);
  assert.strictEqual(set.rank(n / 2), n / 2 - 1);
}

{
  // The constructor takes an iterable, like Map and Set, and builds the tree
  // from the bottom up.
  assert.strictEqual(new SortedMap().size, 0);
  assert.strictEqual(new SortedMap(null).size, 0);
  assert.strictEqual(new SortedSet(undefined).size, 0);
  const map = new SortedMap([[3, 'c'], [1, 'a'], [2, 'b'], [1, 'A']]);
  assert.deepStrictEqual([...map], [[1, 'A'], [2, 'b'], [3, 'c']]);
  const set = new SortedSet('hello');
  assert.deepStrictEqual([...set], ['e', 'h', 'l', 'o']);

  for (const n of [0, 1, 64, 65, 4096, 5000, 200000]) {
    const sorted = Array.from({ length: n }, (_, i) => i * 2);
    const shuffled = [...sorted];
    for (let i = n - 1; i > 0; i--) {
      const j = random(i + 1);
      [shuffled[i], shuffled[j]] = [shuffled[j], shuffled[i]];
    }
    for (const input of [sorted, shuffled]) {
      const built = new SortedMap(input.map((k) => [k, k + 1]));
      const model = new Model(numeric);
      model.keys = [...sorted];
      for (const k of sorted) model.map.set(k, k + 1);
      assert.strictEqual(built.size, n);
      assert.deepStrictEqual(built.at(n >> 1),
                             n === 0 ? undefined : [n & ~1, (n & ~1) + 1]);
      // The built tree can be changed.
      for (let i = 0; i < 200; i++) {
        const key = random(n * 2 + 2);
        if (random(2) === 0) {
          built.set(key, key + 1);
          model.set(key, key + 1);
        } else {
          assert.strictEqual(built.delete(key), model.delete(key));
        }
      }
      checkAgainstModel(built, model, true, [-1, 0, 1, n, n + 1, 2 * n]);
    }
  }

  // Duplicates keep the first key and the last value, as with set().
  const a = { id: 1 };
  const b = { id: 1 };
  const byId = (x, y) => x.id - y.id;
  const objects = new SortedMap([[a, 1], [{ id: 0 }, 0], [b, 2]],
                                { compare: byId });
  assert.deepStrictEqual([...objects.keys()].map((k) => k.id), [0, 1]);
  assert.strictEqual(objects.keys().drop(1).next().value, a);
  assert.strictEqual(objects.get(b), 2);

  // Entries must be objects.
  assert.throws(() => new SortedMap([1]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new SortedMap([null]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new SortedMap(1), TypeError);
  assert.throws(() => new SortedSet([1, 'a']), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new SortedSet([1, NaN]),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

for (const Class of [SortedMap, SortedSet]) {
  const name = Class.name;
  const isMap = Class === SortedMap;
  const insert = (structure, key) => (isMap ? structure.set(key, key) :
    structure.add(key));

  {
    // Empty structure.
    const structure = new Class();
    assert.strictEqual(structure.size, 0);
    assert.strictEqual(structure.first(), undefined);
    assert.strictEqual(structure.last(), undefined);
    assert.strictEqual(structure.at(0), undefined);
    assert.strictEqual(structure.floor(1), undefined);
    assert.strictEqual(structure.ceiling(1), undefined);
    assert.strictEqual(structure.lower(1), undefined);
    assert.strictEqual(structure.higher(1), undefined);
    assert.strictEqual(structure.rank(1), 0);
    assert.strictEqual(structure.has(1), false);
    assert.strictEqual(structure.delete(1), false);
    assert.strictEqual(structure.deleteBetween(undefined, undefined), 0);
    assert.deepStrictEqual([...structure], []);
    assert.deepStrictEqual([...structure.entries()], []);
    assert.strictEqual(Object.prototype.toString.call(structure),
                       `[object ${name}]`);
  }

  {
    // The default ordering accepts numbers, strings or bigints, all of the
    // same type, and not NaN. Keys that compare equal are the same key, so
    // -0 and 0 are the same, and -0 is stored as 0.
    const structure = new Class();
    for (const key of [null, undefined, {}, [], Symbol('s'), true, () => {}]) {
      assert.throws(() => insert(structure, key), {
        code: 'ERR_INVALID_ARG_TYPE',
        message: /must be one of type number, string, or bigint/,
      });
      assert.throws(() => structure.has(key), { code: 'ERR_INVALID_ARG_TYPE' });
    }
    assert.throws(() => insert(structure, NaN), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
    insert(structure, -0);
    assert.ok(Object.is(structure.at(0)?.[0] ?? structure.at(0), 0));
    insert(structure, 0);
    assert.strictEqual(structure.size, 1);
    assert.strictEqual(structure.has(-0), true);
    for (const key of ['1', 1n]) {
      assert.throws(() => insert(structure, key), {
        code: 'ERR_INVALID_ARG_TYPE',
        message: /must be of type number/,
      });
      assert.throws(() => structure.has(key), { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => structure.delete(key),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => structure.floor(key),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => structure.rank(key),
                    { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => structure.deleteBetween(key, undefined),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
    assert.throws(() => structure.has(NaN), { code: 'ERR_INVALID_ARG_VALUE' });
    insert(structure, -Infinity);
    insert(structure, Infinity);
    assert.deepStrictEqual([...structure.keys()], [-Infinity, 0, Infinity]);
    // Once the structure is empty, keys of another type can be added.
    structure.clear();
    insert(structure, 'b');
    insert(structure, 'B');
    insert(structure, '\u{1F600}');
    insert(structure, '\uFFFF');
    // Strings are ordered by UTF-16 code units, as with < and >.
    assert.deepStrictEqual([...structure.keys()],
                           ['B', 'b', '\u{1F600}', '\uFFFF']);
    for (const key of [...structure.keys()]) structure.delete(key);
    insert(structure, 10n ** 30n);
    insert(structure, -1n);
    assert.deepStrictEqual([...structure.keys()], [-1n, 10n ** 30n]);
  }

  {
    // A custom comparator orders any keys. A result that is neither less
    // nor greater than 0 means equal, as with Array.prototype.sort().
    const structure = new Class(undefined, {
      compare: (a, b) => a.length - b.length,
    });
    insert(structure, 'ccc');
    insert(structure, 'a');
    insert(structure, 'bb');
    insert(structure, 'zz');
    assert.deepStrictEqual([...structure.keys()], ['a', 'bb', 'ccc']);
    assert.strictEqual(structure.has('xx'), true);
    const nan = new Class(undefined, { compare: () => NaN });
    insert(nan, 1);
    insert(nan, 2);
    assert.strictEqual(nan.size, 1);
    // Mixed types are fine with a comparator.
    const mixed = new Class(undefined, {
      compare: (a, b) => String(a).localeCompare(String(b)),
    });
    insert(mixed, 2);
    insert(mixed, '1');
    insert(mixed, null);
    insert(mixed, undefined);
    assert.deepStrictEqual([...mixed.keys()], ['1', 2, null, undefined]);

    assert.throws(() => new Class(undefined, { compare: 1 }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Class(undefined, null),
                  { code: 'ERR_INVALID_ARG_TYPE' });

    // An error thrown by the comparator leaves the structure unchanged.
    let fail = false;
    const throwing = new Class(undefined, {
      compare(a, b) {
        if (fail) throw new Error('boom');
        return a - b;
      },
    });
    for (let i = 0; i < 1000; i++) insert(throwing, i);
    fail = true;
    assert.throws(() => insert(throwing, 1000.5), /boom/);
    assert.throws(() => throwing.delete(10), /boom/);
    fail = false;
    assert.strictEqual(throwing.size, 1000);
    assert.strictEqual(throwing.rank(500), 500);

    // The comparator cannot change the structure, but it can read it.
    let target;
    let action;
    const reentrant = new Class(undefined, {
      compare(a, b) {
        if (action !== undefined) {
          const run = action;
          action = undefined;
          run(target);
        }
        return a - b;
      },
    });
    target = reentrant;
    for (let i = 0; i < 100; i++) insert(reentrant, i);
    for (const run of [(t) => insert(t, 1000), (t) => t.delete(5),
                       (t) => t.clear(), (t) => t.deleteBetween(1, 3)]) {
      action = run;
      assert.throws(() => insert(reentrant, 50.5), {
        code: 'ERR_INVALID_STATE',
      });
      action = run;
      assert.throws(() => reentrant.delete(50), { code: 'ERR_INVALID_STATE' });
    }
    action = common.mustCall((t) => assert.strictEqual(t.has(5), true));
    insert(reentrant, 200);
    assert.strictEqual(reentrant.size, 101);
  }

  {
    // at() converts its argument like Array.prototype.at().
    const structure = new Class([10, 20, 30].map((k) => (isMap ? [k, k] : k)));
    const at = (i) => (isMap ? structure.at(i)?.[0] : structure.at(i));
    assert.strictEqual(at(1.5), 20);
    assert.strictEqual(at(-1.5), 30);
    assert.strictEqual(at(NaN), 10);
    assert.strictEqual(at('2'), 30);
    assert.strictEqual(at(-3), 10);
    assert.strictEqual(at(3), undefined);
  }

  {
    // Range options.
    const structure = new Class([1, 2, 3, 4, 5].map((k) => (isMap ? [k, k] :
      k)));
    const between = (isMap ? structure.keysBetween : structure.valuesBetween)
      .bind(structure);
    assert.deepStrictEqual([...between(2, 4)], [2, 3]);
    assert.deepStrictEqual([...between(2, 4, { bounds: '[]' })], [2, 3, 4]);
    assert.deepStrictEqual([...between(2, 4, { bounds: '()' })], [3]);
    assert.deepStrictEqual([...between(2, 4, { bounds: '(]' })], [3, 4]);
    assert.deepStrictEqual([...between(2, 4, { order: 'descending' })],
                           [3, 2]);
    assert.deepStrictEqual([...between(undefined, 3)], [1, 2]);
    assert.deepStrictEqual([...between(3, undefined)], [3, 4, 5]);
    assert.deepStrictEqual(
      [...between(undefined, undefined, { order: 'descending' })],
      [5, 4, 3, 2, 1]);
    assert.deepStrictEqual([...between(4, 2)], []);
    assert.deepStrictEqual([...between(2.5, 2.7)], []);
    assert.deepStrictEqual([...between(0, 10)], [1, 2, 3, 4, 5]);
    for (const options of [{ bounds: '[[' }, { bounds: true },
                           { order: 'up' }]) {
      assert.throws(() => between(1, 2, options),
                    { code: 'ERR_INVALID_ARG_VALUE' });
      assert.throws(() => structure.deleteBetween(1, 2, options),
                    { code: 'ERR_INVALID_ARG_VALUE' });
    }
    assert.throws(() => between(1, 2, null), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => between('1', 2), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => between(1, '2'), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(structure.deleteBetween(4, 2), 0);
    assert.strictEqual(structure.deleteBetween(2, 4, { bounds: '()' }), 1);
    assert.deepStrictEqual([...between()], [1, 2, 4, 5]);
  }

  {
    // Iterators are live: a key added after the last key returned is
    // visited, and a key removed before it is reached is not. Once done, an
    // iterator stays done.
    const structure = new Class();
    for (let i = 0; i < 1000; i += 10) insert(structure, i);
    const iterator = structure.keys();
    assert.strictEqual(iterator.next().value, 0);
    assert.strictEqual(iterator.next().value, 10);
    insert(structure, 5);
    insert(structure, 15);
    structure.delete(20);
    assert.strictEqual(iterator.next().value, 15);
    assert.strictEqual(iterator.next().value, 30);
    // Removing the last key returned is fine.
    structure.delete(30);
    assert.strictEqual(iterator.next().value, 40);
    // Removing many keys, which merges leaves.
    structure.deleteBetween(50, 900);
    assert.deepStrictEqual(iterator.toArray(),
                           [900, 910, 920, 930, 940, 950, 960, 970, 980, 990]);
    insert(structure, 2000);
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

    // An iterator that has not started sees changes made before its first
    // next() call.
    const fresh = structure.values();
    insert(structure, -1);
    assert.strictEqual(fresh.next().value, -1);

    // Adding keys while looping over a structure visits those after the
    // current key.
    const growing = new Class([1].map((k) => (isMap ? [k, k] : k)));
    const visited = [];
    for (const item of growing) {
      const key = isMap ? item[0] : item;
      visited.push(key);
      if (key < 2000) {
        insert(growing, key * 2);
        insert(growing, -key);
      }
    }
    assert.strictEqual(visited.length, 12);
    assert.deepStrictEqual(visited.slice(0, 4), [1, 2, 4, 8]);

    // clear() and adding keys after it, then continuing.
    const cleared = new Class([1, 2, 3].map((k) => (isMap ? [k, k] : k)));
    const clearedIterator = cleared.keys();
    clearedIterator.next();
    cleared.clear();
    insert(cleared, 0);
    insert(cleared, 9);
    assert.deepStrictEqual([...clearedIterator], [9]);

    // Descending range iterators are live too.
    const down = new Class();
    for (let i = 0; i < 500; i++) insert(down, i);
    const between = isMap ? down.keysBetween : down.valuesBetween;
    const reverse = between.call(down, 100, 400, { order: 'descending' });
    assert.strictEqual(reverse.next().value, 399);
    down.delete(398);
    insert(down, 398.5);
    insert(down, 399.5);
    assert.strictEqual(reverse.next().value, 398.5);
    assert.strictEqual(reverse.next().value, 397);
    down.deleteBetween(102, 397);
    assert.deepStrictEqual(reverse.toArray(), [101, 100]);
  }

  {
    // forEach() follows the same rules.
    const structure = new Class([1, 2, 3, 4].map((k) => (isMap ? [k, k * 10] :
      k)));
    const calls = [];
    const thisArg = {};
    structure.forEach(function(value, key, target) {
      assert.strictEqual(this, thisArg);
      assert.strictEqual(target, structure);
      calls.push([value, key]);
      if (key === 1) {
        structure.delete(2);
        insert(structure, 2.5);
        insert(structure, 0);
      }
    }, thisArg);
    assert.deepStrictEqual(calls, isMap ?
      [[10, 1], [2.5, 2.5], [30, 3], [40, 4]] :
      [[1, 1], [2.5, 2.5], [3, 3], [4, 4]]);
    assert.throws(() => structure.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  {
    // Iterator objects.
    const structure = new Class([2, 1].map((k) => (isMap ? [k, `${k}`] : k)));
    const iterator = structure.keys();
    assert.strictEqual(Object.prototype.toString.call(iterator),
                       '[object Sorted Iterator]');
    assert.strictEqual(iterator[Symbol.iterator](), iterator);
    assert.deepStrictEqual(structure.keys().map((k) => k * 2).toArray(),
                           [2, 4]);
    assert.deepStrictEqual(Object.keys(Class.prototype), []);
    if (isMap) {
      assert.strictEqual(structure[Symbol.iterator], structure.entries);
      assert.deepStrictEqual([...structure.entries()], [[1, '1'], [2, '2']]);
      assert.deepStrictEqual([...structure.values()], ['1', '2']);
      assert.deepStrictEqual([...structure.entriesBetween(1, 2)], [[1, '1']]);
      assert.deepStrictEqual([...structure.valuesBetween(1, 3)], ['1', '2']);
    } else {
      assert.strictEqual(structure[Symbol.iterator], structure.values);
      assert.strictEqual(structure.keys, structure.values);
      assert.deepStrictEqual([...structure.entries()], [[1, 1], [2, 2]]);
    }
  }

  {
    // inspect()
    const structure = new Class([1, 2].map((k) => (isMap ? [k, 'x'] : k)));
    assert.strictEqual(inspect(structure),
                       isMap ? `${name}(2) { 1 => 'x', 2 => 'x' }` :
                         `${name}(2) { 1, 2 }`);
    assert.strictEqual(inspect(new Class()), `${name}(0) {}`);
    assert.strictEqual(inspect({ a: { b: structure } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
    const big = new Class();
    for (let i = 0; i < 200; i++) insert(big, i);
    assert.strictEqual(inspect(big, { maxArrayLength: 3 }), isMap ?
      `${name}(200) { 0 => 0, 1 => 1, 2 => 2, ... 197 more items }` :
      `${name}(200) { 0, 1, 2, ... 197 more items }`);
    assert.strictEqual(inspect(big, { maxArrayLength: 1, breakLength: 20 }),
                       isMap ?
                         `${name}(200) {\n  0 => 0,\n  ... 199 more items\n}` :
                         `${name}(200) {\n  0,\n  ... 199 more items\n}`);
    // Nested structures are indented.
    const nested = new SortedMap([[1, big]]);
    assert.strictEqual(
      inspect(nested, { maxArrayLength: 1, breakLength: 20 }),
      'SortedMap(1) {\n  1 => ' +
      (isMap ? `${name}(200) {\n    0 => 0,\n    ... 199 more items\n  }` :
        `${name}(200) {\n    0,\n    ... 199 more items\n  }`) + '\n}');
  }
}

{
  // SortedMap specifics.
  const map = new SortedMap();
  assert.strictEqual(map.get(1), undefined);
  map.set(1, 'a').set(2, 'b');
  map.set(1, 'A');
  assert.strictEqual(map.size, 2);
  assert.strictEqual(map.get(1), 'A');
  assert.deepStrictEqual(map.floor(1.5), [1, 'A']);
  assert.deepStrictEqual(map.higher(1), [2, 'b']);
  // Values can be anything, including undefined.
  map.set(3, undefined);
  assert.strictEqual(map.has(3), true);
  assert.strictEqual(map.get(3), undefined);
  assert.deepStrictEqual(map.last(), [3, undefined]);
}

{
  // clear() releases the values, whatever was called before it.
  setFlagsFromString('--expose-gc');
  const gc = runInNewContext('gc');
  const compare = (a, b) => a - b;
  const maps = [];
  const refs = [undefined, compare].map((compare) => {
    const map = new SortedMap(undefined, { compare });
    for (let i = 0; i < 1000; i++) map.set(i, { i });
    map.delete(500);
    const ref = new WeakRef(map.at(10)[1]);
    map.has(10);
    map.clear();
    // The map itself stays alive.
    maps.push(map);
    return ref;
  });
  process.on('exit', () => {
    for (const map of maps) assert.strictEqual(map.size, 0);
  });
  // A WeakRef keeps its target alive until the end of the current job.
  setImmediate(common.mustCall(() => {
    gc();
    for (const ref of refs) assert.strictEqual(ref.deref(), undefined);
  }));
}

{
  // Building from unsorted entries keeps the first key and the last value of
  // equal keys, for each type of key and with a comparator, whose NaN results
  // mean equal.
  const byText = (a, b) => (a.text < b.text ? -1 : a.text > b.text ? 1 : NaN);
  const text = (n) => `${n}`.padStart(5, '0');
  const kinds = [
    { makeKey: (n) => n - 50.5 },
    { makeKey: text },
    { makeKey: (n) => BigInt(n) - 50n },
    { makeKey: (n) => ({ text: text(n) }), compare: byText },
    { makeKey: (n) => n, compare: (a, b) => b - a, descending: true },
  ];
  for (const { makeKey, compare, descending } of kinds) {
    for (const n of [2, 7, 8, 9, 16, 17, 64, 65, 200, 1000]) {
      const model = new Map();
      const entries = [];
      for (let i = 0; i < n; i++) {
        const number = random(n);
        const key = makeKey(number);
        entries.push([key, i]);
        model.set(number, [model.get(number)?.[0] ?? key, i]);
      }
      const expected = [...model.keys()]
        .sort(descending ? (a, b) => b - a : numeric)
        .map((number) => model.get(number));
      const map = new SortedMap(entries, { compare });
      const actual = [...map];
      assert.deepStrictEqual(actual, expected);
      // The same keys, not only equal ones.
      actual.forEach(({ 0: key }, i) => assert.strictEqual(key, expected[i][0]));
      const set = new SortedSet(entries.map((e) => e[0]), { compare });
      assert.deepStrictEqual([...set], expected.map((e) => e[0]));
      assert.deepStrictEqual(map.at(-1), expected.at(-1));
    }
  }
  assert.deepStrictEqual([...new SortedSet([3, Infinity, -0, -Infinity, 1])],
                         [-Infinity, 0, 1, 3, Infinity]);
}

{
  // Removing a range, small or large, leaves the other entries, and iterators
  // go on after the last key that they returned.
  for (const compare of [undefined, numeric]) {
    for (let round = 0; round < 60; round++) {
      const n = 100 + random(3000);
      const entries = Array.from({ length: n }, (_, i) => [i * 2, i]);
      const map = new SortedMap(entries, { compare });
      const set = new SortedSet(map.keys(), { compare });
      const steps = random(n);
      const iterator = map.entries();
      for (let i = 0; i < steps; i++) iterator.next();
      const low = random(2 * n);
      const high = round % 10 === 0 ? 2 * n : low + random(2 * n);
      const rest = entries.filter(([key]) => key < low || key >= high);
      assert.strictEqual(map.deleteBetween(low, high), n - rest.length);
      assert.strictEqual(set.deleteBetween(low, high), n - rest.length);
      assert.strictEqual(map.size, rest.length);
      assert.deepStrictEqual([...map], rest);
      assert.deepStrictEqual([...set], rest.map((e) => e[0]));
      const last = steps === 0 ? -1 : (steps - 1) * 2;
      assert.deepStrictEqual([...iterator], rest.filter((e) => e[0] > last));
      // The tree can still be changed, and counts its keys correctly.
      map.set(low, 'low').delete(0);
      const after = [...map];
      for (let i = 0; i < after.length; i += 97) {
        assert.deepStrictEqual(map.at(i), after[i]);
        assert.strictEqual(map.rank(after[i][0]), i);
      }
    }
  }
}

{
  // Maps with different types of keys do not affect each other.
  const numbers = new SortedMap();
  const strings = new SortedMap();
  const bigints = new SortedMap();
  for (let i = 0; i < 500; i++) {
    const n = (i * 7) % 500;
    numbers.set(n, i);
    strings.set(String(n).padStart(3, '0'), i);
    bigints.set(BigInt(n), i);
  }
  for (let n = 0; n < 500; n += 2) {
    assert.strictEqual(numbers.delete(n), true);
    assert.strictEqual(strings.delete(String(n).padStart(3, '0')), true);
    assert.strictEqual(bigints.delete(BigInt(n)), true);
  }
  for (let n = 0; n < 500; n++) {
    const odd = n % 2 === 1;
    assert.strictEqual(numbers.has(n), odd);
    assert.strictEqual(strings.has(String(n).padStart(3, '0')), odd);
    assert.strictEqual(bigints.has(BigInt(n)), odd);
  }
  assert.throws(() => numbers.get('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => strings.get(1), { code: 'ERR_INVALID_ARG_TYPE' });
}
