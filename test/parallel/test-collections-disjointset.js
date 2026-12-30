// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/disjointset is an experimental feature and might change ' +
  'at any time');

const { DisjointSet, KeyedDisjointSet } =
  require('node:collections/disjointset');

assert.throws(() => require('collections/disjointset'),
              { code: 'MODULE_NOT_FOUND' });

let seed = 7;
function random() {
  seed = (seed * 1103515245 + 12345) >>> 0;
  return seed / 2 ** 32;
}

// A naive model: each element maps to a set label, and union relabels.
class Model {
  label = [];
  add() {
    this.label.push(this.label.length);
    return this.label.length - 1;
  }
  union(a, b) {
    const from = this.label[a];
    const to = this.label[b];
    if (from === to) return false;
    for (let i = 0; i < this.label.length; i++) {
      if (this.label[i] === from) this.label[i] = to;
    }
    return true;
  }
  connected(a, b) { return this.label[a] === this.label[b]; }
  sizeOf(x) { return this.label.filter((l) => l === this.label[x]).length; }
  get count() { return new Set(this.label).size; }
  groups() {
    const groups = new Map();
    for (let i = 0; i < this.label.length; i++) {
      if (!groups.has(this.label[i])) groups.set(this.label[i], []);
      groups.get(this.label[i]).push(i);
    }
    return [...groups.values()];
  }
}

{
  // Empty set.
  const set = new DisjointSet();
  assert.strictEqual(set.size, 0);
  assert.strictEqual(set.count, 0);
  assert.deepStrictEqual([...set.groups()], []);
  assert.throws(() => set.find(0), { code: 'ERR_OUT_OF_RANGE' });
  assert.strictEqual(Object.prototype.toString.call(set),
                     '[object DisjointSet]');
  assert.strictEqual(inspect(set), 'DisjointSet(0) []');
}

{
  // Randomized model test, including growth with add().
  const set = new DisjointSet(5);
  const model = new Model();
  for (let i = 0; i < 5; i++) model.add();
  for (let i = 0; i < 3000; i++) {
    const r = random();
    const a = Math.floor(random() * model.label.length);
    const b = Math.floor(random() * model.label.length);
    if (r < 0.05) {
      assert.strictEqual(set.add(), model.add());
    } else if (r < 0.4) {
      assert.strictEqual(set.union(a, b), model.union(a, b));
    } else if (r < 0.7) {
      assert.strictEqual(set.connected(a, b), model.connected(a, b));
      assert.strictEqual(set.find(a) === set.find(b), model.connected(a, b));
    } else {
      assert.strictEqual(set.sizeOf(a), model.sizeOf(a));
    }
    assert.strictEqual(set.size, model.label.length);
    assert.strictEqual(set.count, model.count);
  }
  assert.deepStrictEqual([...set.groups()], model.groups());
  // find() returns an element of the same set.
  for (let x = 0; x < set.size; x++) {
    assert.ok(model.connected(x, set.find(x)));
  }
}

{
  // union(), connected(), sizeOf(), count and groups().
  const set = new DisjointSet(6);
  assert.strictEqual(set.count, 6);
  assert.strictEqual(set.union(0, 3), true);
  assert.strictEqual(set.union(3, 0), false);
  assert.strictEqual(set.union(4, 3), true);
  assert.strictEqual(set.union(1, 5), true);
  assert.strictEqual(set.union(2, 2), false);
  assert.strictEqual(set.count, 3);
  assert.strictEqual(set.connected(0, 4), true);
  assert.strictEqual(set.connected(0, 1), false);
  assert.strictEqual(set.sizeOf(4), 3);
  assert.strictEqual(set.sizeOf(2), 1);
  assert.deepStrictEqual([...set.groups()], [[0, 3, 4], [1, 5], [2]]);
  assert.strictEqual(set.add(), 6);
  assert.strictEqual(set.count, 4);
  assert.strictEqual(set.sizeOf(6), 1);
  assert.strictEqual(inspect(set),
                     'DisjointSet(7) [ [ 0, 3, 4 ], [ 1, 5 ], [ 2 ], [ 6 ] ]');
  assert.strictEqual(inspect({ a: { b: set } }, { depth: 1 }),
                     '{ a: { b: [DisjointSet] } }');
}

{
  // groups() is a snapshot taken when it is called.
  const set = new DisjointSet(4);
  set.union(0, 1);
  const groups = set.groups();
  assert.strictEqual(Object.prototype.toString.call(groups),
                     '[object DisjointSet Groups Iterator]');
  assert.strictEqual(groups[Symbol.iterator](), groups);
  assert.deepStrictEqual(groups.next(), { value: [0, 1], done: false });
  set.union(2, 3);
  set.add();
  assert.deepStrictEqual([...groups], [[2], [3]]);
  assert.deepStrictEqual(groups.next(), { value: undefined, done: true });
  // Iterator helpers.
  assert.deepStrictEqual(set.groups().map((group) => group.length).toArray(),
                         [2, 2, 1]);
}

{
  // A long chain stays correct and fast with path halving.
  const size = 100000;
  const set = new DisjointSet(size);
  for (let i = 1; i < size; i++) set.union(i - 1, i);
  assert.strictEqual(set.count, 1);
  assert.strictEqual(set.sizeOf(size - 1), size);
  assert.strictEqual(set.connected(0, size - 1), true);
}

{
  // Validation.
  assert.throws(() => new DisjointSet(-1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new DisjointSet(1.5), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new DisjointSet(2 ** 30 + 1),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new DisjointSet('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  const set = new DisjointSet(3);
  for (const method of ['find', 'sizeOf']) {
    assert.throws(() => set[method](3), {
      code: 'ERR_OUT_OF_RANGE',
      message: /It must be >= 0 and < 3\. Received 3/,
    });
    assert.throws(() => set[method](-1), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => set[method](0.5), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => set[method](2 ** 32), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => set[method]('0'), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => set[method](), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const method of ['union', 'connected']) {
    assert.throws(() => set[method](0, 3), {
      code: 'ERR_OUT_OF_RANGE',
      message: /"b"/,
    });
    assert.throws(() => set[method](NaN, 0), {
      code: 'ERR_OUT_OF_RANGE',
      message: /"a"/,
    });
  }
  // -0 is the element 0.
  assert.strictEqual(set.find(-0), 0);
  assert.strictEqual(set.count, 3);
}

// KeyedDisjointSet

{
  // Empty set.
  const set = new KeyedDisjointSet();
  assert.strictEqual(set.size, 0);
  assert.strictEqual(set.count, 0);
  assert.strictEqual(set.find('a'), undefined);
  assert.strictEqual(set.has('a'), false);
  assert.strictEqual(set.connected('a', 'a'), false);
  assert.strictEqual(set.sizeOf('a'), 0);
  assert.deepStrictEqual([...set], []);
  assert.deepStrictEqual([...set.groups()], []);
  assert.strictEqual(Object.prototype.toString.call(set),
                     '[object KeyedDisjointSet]');
  assert.strictEqual(inspect(set), 'KeyedDisjointSet(0) []');
}

{
  // Randomized model test.
  const set = new KeyedDisjointSet();
  const model = new Model();
  const index = new Map();
  const keyOf = (i) => `k${i}`;
  for (let i = 0; i < 3000; i++) {
    const a = Math.floor(random() * 200);
    const b = Math.floor(random() * 200);
    const r = random();
    const added = r < 0.1 ? [a] : (r < 0.4 ? [a, b] : []);
    for (const k of added) {
      if (!index.has(k)) index.set(k, model.add());
    }
    if (r < 0.1) {
      assert.strictEqual(set.add(keyOf(a)), set);
    } else if (r < 0.4) {
      assert.strictEqual(set.union(keyOf(a), keyOf(b)),
                         model.union(index.get(a), index.get(b)));
    } else if (r < 0.7) {
      const expected = index.has(a) && index.has(b) &&
        model.connected(index.get(a), index.get(b));
      assert.strictEqual(set.connected(keyOf(a), keyOf(b)), expected);
    } else {
      assert.strictEqual(set.has(keyOf(a)), index.has(a));
      assert.strictEqual(set.sizeOf(keyOf(a)),
                         index.has(a) ? model.sizeOf(index.get(a)) : 0);
      const found = set.find(keyOf(a));
      if (index.has(a)) {
        assert.ok(model.connected(index.get(a),
                                  index.get(Number(found.slice(1)))));
      } else {
        assert.strictEqual(found, undefined);
      }
    }
    assert.strictEqual(set.size, model.label.length);
    assert.strictEqual(set.count, model.count);
  }
  const keys = [...index.keys()].sort((x, y) => index.get(x) - index.get(y));
  assert.deepStrictEqual([...set.keys()], keys.map(keyOf));
  const byElement = new Map([...index].map(([k, e]) => [e, keyOf(k)]));
  assert.deepStrictEqual(
    [...set.groups()],
    model.groups().map((group) => group.map((e) => byElement.get(e))));
}

{
  // Keys use SameValueZero, union() adds missing keys, and groups() are in
  // insertion order.
  const object = {};
  const set = new KeyedDisjointSet(['a', NaN, -0]);
  assert.strictEqual(set.size, 3);
  assert.strictEqual(set.count, 3);
  set.add('a');
  assert.strictEqual(set.size, 3);
  assert.strictEqual(set.has(NaN), true);
  assert.strictEqual(set.has(0), true);
  assert.strictEqual(set.union(object, 'a'), true);
  assert.strictEqual(set.union(NaN, 0), true);
  assert.strictEqual(set.union(0, NaN), false);
  assert.strictEqual(set.connected('a', object), true);
  assert.strictEqual(set.connected('a', NaN), false);
  assert.strictEqual(set.connected(-0, NaN), true);
  assert.strictEqual(set.sizeOf(object), 2);
  assert.ok(['a', object].includes(set.find(object)));
  assert.deepStrictEqual([...set.groups()], [['a', object], [NaN, 0]]);
  assert.ok(Object.is([...set.keys()][2], 0));
  assert.strictEqual(set[Symbol.iterator], set.keys);
  assert.strictEqual(inspect(set),
                     "KeyedDisjointSet(4) [ [ 'a', {} ], [ NaN, 0 ] ]");
  assert.strictEqual(inspect({ a: { b: set } }, { depth: 1 }),
                     '{ a: { b: [KeyedDisjointSet] } }');
  assert.throws(() => new KeyedDisjointSet(1), TypeError);
}

{
  // keys() is live: keys added before it is done are visited, and once it
  // is done it stays done.
  const set = new KeyedDisjointSet(['a', 'b']);
  const keys = set.keys();
  assert.strictEqual(Object.prototype.toString.call(keys),
                     '[object KeyedDisjointSet Iterator]');
  assert.strictEqual(keys.next().value, 'a');
  set.union('c', 'a');
  assert.deepStrictEqual([...keys], ['b', 'c']);
  set.add('d');
  assert.deepStrictEqual(keys.next(), { value: undefined, done: true });
  assert.deepStrictEqual(set.keys().filter((k) => k > 'b').toArray(),
                         ['c', 'd']);
  // groups() is a snapshot.
  const groups = set.groups();
  set.union('b', 'd');
  set.add('e');
  assert.deepStrictEqual([...groups], [['a', 'c'], ['b'], ['d']]);
  assert.deepStrictEqual([...set.groups()], [['a', 'c'], ['b', 'd'], ['e']]);
}
