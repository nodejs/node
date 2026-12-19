// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { min: MathMin } = Math;
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/ringbuffer is an experimental feature and might change at ' +
  'any time');

const {
  RingBuffer,
  Float64RingBuffer,
  SlidingWindow,
} = require('node:collections/ringbuffer');

assert.throws(() => require('collections/ringbuffer'),
              { code: 'MODULE_NOT_FOUND' });

for (const Ring of [RingBuffer, Float64RingBuffer]) {
  const name = Ring.name;

  {
    // Empty buffer.
    const ring = new Ring();
    assert.strictEqual(ring.size, 0);
    assert.strictEqual(ring.capacity, Infinity);
    assert.strictEqual(ring.shift(), undefined);
    assert.strictEqual(ring.pop(), undefined);
    assert.strictEqual(ring.at(0), undefined);
    assert.deepStrictEqual([...ring], []);
    assert.strictEqual(Object.prototype.toString.call(ring),
                       `[object ${name}]`);
  }

  {
    // Push, unshift, shift and pop across growth and wraparound.
    const ring = new Ring();
    const model = [];
    for (let i = 0; i < 1000; i++) {
      switch (i % 7) {
        case 0:
        case 1:
        case 2:
          assert.strictEqual(ring.push(i), model.push(i));
          break;
        case 3:
        case 4:
          assert.strictEqual(ring.unshift(i), model.unshift(i));
          break;
        case 5:
          assert.strictEqual(ring.shift(), model.shift());
          break;
        default:
          assert.strictEqual(ring.pop(), model.pop());
      }
      assert.strictEqual(ring.size, model.length);
    }
    assert.deepStrictEqual(ring.toArray(), model);
    assert.deepStrictEqual([...ring], model);
    for (let i = -model.length - 1; i <= model.length; i++) {
      assert.strictEqual(ring.at(i), model.at(i));
    }
    // at() converts its argument like Array.prototype.at().
    assert.strictEqual(ring.at(1.5), model.at(1.5));
    assert.strictEqual(ring.at(-1.5), model.at(-1.5));
    assert.strictEqual(ring.at(NaN), model.at(NaN));
    assert.strictEqual(ring.at('2'), model.at('2'));
  }

  {
    // set()
    const ring = Ring.from([1, 2, 3]);
    ring.set(0, 10);
    ring.set(-1, 30);
    assert.deepStrictEqual(ring.toArray(), [10, 2, 30]);
    assert.throws(() => ring.set(3, 0), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => ring.set(-4, 0), { code: 'ERR_OUT_OF_RANGE' });
  }

  {
    // includes() uses SameValueZero.
    const ring = Ring.from([1, NaN, -0]);
    assert.strictEqual(ring.includes(NaN), true);
    assert.strictEqual(ring.includes(0), true);
    assert.strictEqual(ring.includes(-0), true);
    assert.strictEqual(ring.includes(2), false);
    assert.strictEqual(ring.includes('1'), false);
  }

  {
    // trimFront(), trimBack() and clear().
    const ring = Ring.from([1, 2, 3, 4, 5, 6]);
    assert.strictEqual(ring.trimFront(2), 2);
    assert.strictEqual(ring.trimBack(1), 1);
    assert.deepStrictEqual(ring.toArray(), [3, 4, 5]);
    assert.strictEqual(ring.trimFront(10), 3);
    assert.strictEqual(ring.size, 0);
    ring.push(7);
    assert.strictEqual(ring.trimBack(10), 1);
    ring.push(8);
    ring.push(9);
    ring.clear();
    assert.strictEqual(ring.size, 0);
    assert.deepStrictEqual(ring.toArray(), []);
    for (const count of [-1, 1.5, '1', undefined]) {
      assert.throws(() => ring.trimFront(count), {
        code: count === -1 || count === 1.5 ?
          'ERR_OUT_OF_RANGE' : 'ERR_INVALID_ARG_TYPE',
      });
    }
  }

  {
    // Bounded capacity, overflow 'overwrite' (the default).
    const ring = new Ring({ capacity: 3 });
    assert.strictEqual(ring.capacity, 3);
    for (let i = 1; i <= 5; i++) ring.push(i);
    assert.deepStrictEqual(ring.toArray(), [3, 4, 5]);
    ring.unshift(0);
    assert.deepStrictEqual(ring.toArray(), [0, 3, 4]);
    // A capacity that is not a power of two.
    const window = Ring.from(Array.from({ length: 100 }, (_, i) => i),
                             { capacity: 10 });
    assert.deepStrictEqual(window.toArray(),
                           [90, 91, 92, 93, 94, 95, 96, 97, 98, 99]);
  }

  {
    // Bounded capacity, overflow 'throw'.
    const ring = new Ring({ capacity: 2, overflow: 'throw' });
    ring.push(1);
    ring.unshift(0);
    assert.throws(() => ring.push(2), { code: 'ERR_INVALID_STATE' });
    assert.throws(() => ring.unshift(2), { code: 'ERR_INVALID_STATE' });
    assert.deepStrictEqual(ring.toArray(), [0, 1]);
  }

  {
    // Option validation.
    assert.throws(() => new Ring(null), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Ring({ capacity: 0 }), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Ring({ capacity: 1.5 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Ring({ capacity: '1' }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Ring({ overflow: 'grow' }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }

  {
    // keys(), values(), entries() and forEach().
    const ring = Ring.from([10, 20, 30]);
    assert.deepStrictEqual([...ring.keys()], [0, 1, 2]);
    assert.deepStrictEqual([...ring.values()], [10, 20, 30]);
    assert.deepStrictEqual([...ring.entries()], [[0, 10], [1, 20], [2, 30]]);
    assert.strictEqual(ring[Symbol.iterator], ring.values);
    // Like Map.prototype[Symbol.iterator], the alias is not enumerable.
    assert.deepStrictEqual(
      Reflect.ownKeys(Ring.prototype).filter((key) =>
        Object.prototype.propertyIsEnumerable.call(Ring.prototype, key)),
      []);
    const iterator = ring.values();
    assert.strictEqual(Object.prototype.toString.call(iterator),
                       '[object RingBuffer Iterator]');
    assert.strictEqual(iterator[Symbol.iterator](), iterator);
    // Iterator helpers are inherited from %IteratorPrototype%.
    assert.deepStrictEqual(ring.values().map((x) => x / 10).toArray(),
                           [1, 2, 3]);
    const calls = [];
    const thisArg = {};
    ring.forEach(function(value, index, target) {
      assert.strictEqual(this, thisArg);
      assert.strictEqual(target, ring);
      calls.push([value, index]);
    }, thisArg);
    assert.deepStrictEqual(calls, [[10, 0], [20, 1], [30, 2]]);
    assert.throws(() => ring.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  {
    // Iterators are live, like Map iterators: items pushed before the end are
    // visited, items removed before they are reached are not, and an
    // iterator that is done stays done.
    const ring = Ring.from([1, 2, 3, 4, 5]);
    const iterator = ring.values();
    assert.strictEqual(iterator.next().value, 1);
    ring.push(6);
    assert.strictEqual(ring.shift(), 1);
    assert.strictEqual(ring.shift(), 2);
    assert.strictEqual(iterator.next().value, 3);
    ring.unshift(0);
    assert.strictEqual(iterator.next().value, 4);
    ring.trimFront(4);
    assert.deepStrictEqual([...iterator], [6]);
    ring.push(7);
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

    const visited = [];
    const looped = Ring.from([1, 2, 3]);
    for (const value of looped) {
      visited.push(value);
      if (value < 5) looped.push(value + 3);
      looped.shift();
    }
    assert.deepStrictEqual(visited, [1, 2, 3, 4, 5, 6, 7]);

    const forEachVisited = [];
    const each = Ring.from([1, 2, 3]);
    each.forEach((value) => {
      forEachVisited.push(value);
      if (value === 1) each.trimFront(2);
      if (value === 3) each.push(4);
    });
    assert.deepStrictEqual(forEachVisited, [1, 3, 4]);

    // clear() ends live iterators, but items pushed after it are visited.
    const cleared = Ring.from([1, 2, 3]);
    const clearedIterator = cleared.values();
    clearedIterator.next();
    cleared.clear();
    cleared.push(9);
    assert.deepStrictEqual([...clearedIterator], [9]);
  }

  {
    // inspect()
    const ring = Ring.from([1, 2]);
    assert.strictEqual(inspect(ring), `${name}(2) [ 1, 2 ]`);
    assert.strictEqual(inspect({ a: { b: ring } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
  }
}

{
  // RingBuffer holds any value and releases removed values.
  const ring = new RingBuffer();
  const object = {};
  ring.push(object);
  ring.push('x');
  ring.push(undefined);
  assert.deepStrictEqual(ring.toArray(), [object, 'x', undefined]);
  assert.strictEqual(ring.includes(undefined), true);
  assert.strictEqual(ring.shift(), object);
}

{
  // Float64RingBuffer only holds numbers.
  const ring = new Float64RingBuffer();
  for (const value of ['1', 1n, null, undefined, {}]) {
    assert.throws(() => ring.push(value), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => ring.unshift(value), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  ring.push(1);
  assert.throws(() => ring.set(0, '1'), { code: 'ERR_INVALID_ARG_TYPE' });

  // toFloat64Array() copies the items in order, including after wraparound.
  const wrapped = new Float64RingBuffer({ capacity: 4 });
  for (let i = 0; i < 6; i++) wrapped.push(i);
  const array = wrapped.toFloat64Array();
  assert.ok(array instanceof Float64Array);
  assert.deepStrictEqual([...array], [2, 3, 4, 5]);
  array[0] = 100;
  assert.strictEqual(wrapped.at(0), 2);
  assert.deepStrictEqual(new Float64RingBuffer().toFloat64Array(),
                         new Float64Array(0));
}

{
  // Random operations, including growth, wraparound, overwriting, bulk
  // removals and live iterators, checked against a simple model that counts
  // the absolute index of the front item directly.
  let seed = 1;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
  for (const Ring of [RingBuffer, Float64RingBuffer]) {
    for (const capacity of [Infinity, 1, 5, 8, 13]) {
      const ring = new Ring({ capacity });
      const model = [];
      let base = 0;
      let iterators = [];
      for (let step = 0; step < 4000; step++) {
        const value = step;
        switch (random(9)) {
          case 0:
          case 1:
            assert.strictEqual(ring.push(value), MathMin(model.length + 1, capacity));
            model.push(value);
            if (model.length > capacity) {
              model.shift();
              base++;
            }
            break;
          case 2:
            assert.strictEqual(ring.unshift(value), MathMin(model.length + 1, capacity));
            if (model.length === capacity) model.pop();
            model.unshift(value);
            base--;
            break;
          case 3:
            if (model.length > 0) base++;
            assert.strictEqual(ring.shift(), model.shift());
            break;
          case 4:
            assert.strictEqual(ring.pop(), model.pop());
            break;
          case 5: {
            const count = random(4);
            const removed = MathMin(count, model.length);
            assert.strictEqual(ring.trimFront(count), removed);
            model.splice(0, removed);
            base += removed;
            break;
          }
          case 6:
            if (random(20) === 0) {
              base += model.length;
              model.length = 0;
              ring.clear();
            } else {
              const count = random(3);
              assert.strictEqual(ring.trimBack(count), MathMin(count, model.length));
              model.length -= MathMin(count, model.length);
            }
            break;
          case 7:
            if (iterators.length < 4) {
              iterators.push({ iterator: ring.values(), next: base, done: false });
            }
            break;
          case 8:
            for (const it of iterators) {
              const result = it.iterator.next();
              let index = it.next - base;
              if (index < 0) index = 0;
              if (it.done || index >= model.length) {
                it.done = true;
                assert.deepStrictEqual(result, { value: undefined, done: true });
              } else {
                it.next = base + index + 1;
                assert.deepStrictEqual(result, { value: model[index], done: false });
              }
            }
            iterators = iterators.filter((it) => !it.done);
            break;
        }
        assert.strictEqual(ring.size, model.length);
      }
      assert.deepStrictEqual(ring.toArray(), model);
    }
  }
}

{
  // SlidingWindow requires an integer capacity.
  for (const options of [undefined, null, 1, {}, { capacity: 0 },
                         { capacity: 1.5 }, { capacity: Infinity },
                         { capacity: 2 ** 31 }, { capacity: '3' }]) {
    assert.throws(() => new SlidingWindow(options),
                  { code: /^ERR_(INVALID_ARG_TYPE|OUT_OF_RANGE)$/ });
  }
  const window = new SlidingWindow({ capacity: 3 });
  assert.strictEqual(window.size, 0);
  assert.strictEqual(window.capacity, 3);
  assert.strictEqual(window.at(0), undefined);
  assert.strictEqual(window.at(-1), undefined);
  assert.deepStrictEqual([...window], []);
  assert.strictEqual(Object.prototype.toString.call(window),
                     '[object SlidingWindow]');
  assert.strictEqual(window[Symbol.iterator], window.values);
  assert.strictEqual(typeof window.shift, 'undefined');
  assert.strictEqual(typeof window.unshift, 'undefined');
  assert.strictEqual(typeof window.pop, 'undefined');
}

{
  // SlidingWindow keeps the most recent items, oldest first.
  const window = new SlidingWindow({ capacity: 3 });
  assert.strictEqual(window.push('a'), 1);
  assert.strictEqual(window.push('b'), 2);
  assert.strictEqual(window.push('c'), 3);
  assert.strictEqual(window.push('d'), 3);
  assert.deepStrictEqual(window.toArray(), ['b', 'c', 'd']);
  assert.strictEqual(window.at(0), 'b');
  assert.strictEqual(window.at(-1), 'd');
  assert.strictEqual(window.at(1.7), 'c');
  assert.strictEqual(window.at('2'), 'd');
  assert.strictEqual(window.at(NaN), 'b');
  assert.strictEqual(window.at(3), undefined);
  assert.strictEqual(window.at(-4), undefined);
  assert.deepStrictEqual([...window.keys()], [0, 1, 2]);
  assert.deepStrictEqual([...window.entries()],
                         [[0, 'b'], [1, 'c'], [2, 'd']]);
  assert.strictEqual(window.includes('a'), false);
  assert.strictEqual(window.includes('d'), true);
  assert.strictEqual(inspect(window), "SlidingWindow(3) [ 'b', 'c', 'd' ]");
  assert.strictEqual(inspect({ window }, { depth: 0 }),
                     '{ window: [SlidingWindow] }');

  const seen = [];
  window.forEach(function(value, index, w) {
    assert.strictEqual(this, seen);
    assert.strictEqual(w, window);
    seen.push([index, value]);
  }, seen);
  assert.deepStrictEqual(seen, [[0, 'b'], [1, 'c'], [2, 'd']]);
  assert.throws(() => window.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

  window.clear();
  assert.strictEqual(window.size, 0);
  assert.deepStrictEqual(window.toArray(), []);
  window.push('e');
  assert.deepStrictEqual(window.toArray(), ['e']);
}

{
  // SlidingWindow holds any value and compares with SameValueZero.
  const window = new SlidingWindow({ capacity: 4 });
  const object = {};
  for (const value of [object, undefined, -0, NaN]) window.push(value);
  assert.deepStrictEqual(window.toArray(), [object, undefined, -0, NaN]);
  assert.strictEqual(window.includes(undefined), true);
  assert.strictEqual(window.includes(0), true);
  assert.strictEqual(window.includes(NaN), true);
  window.push(1);
  assert.strictEqual(window.includes(object), false);
}

{
  // SlidingWindow.from() keeps the last capacity items.
  const window = SlidingWindow.from(new Set([1, 2, 3, 4, 5]), { capacity: 2 });
  assert.deepStrictEqual(window.toArray(), [4, 5]);
  assert.throws(() => SlidingWindow.from([1]), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // SlidingWindow iterators and forEach() are live.
  const window = new SlidingWindow({ capacity: 3 });
  window.push(1);
  window.push(2);
  const iterator = window.values();
  assert.deepStrictEqual(iterator.next(), { value: 1, done: false });
  window.push(3);
  window.push(4);
  window.push(5);
  // 2 was overwritten before the iterator reached it.
  assert.deepStrictEqual(iterator.next(), { value: 3, done: false });
  window.push(6);
  window.push(7);
  // So was 4, and the window is [5, 6, 7].
  assert.deepStrictEqual(iterator.next(), { value: 5, done: false });
  assert.deepStrictEqual(iterator.next(), { value: 6, done: false });
  assert.deepStrictEqual(iterator.next(), { value: 7, done: false });
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  window.push(8);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

  const visited = [];
  window.forEach((value) => {
    visited.push(value);
    if (value < 10) window.push(value + 10);
  });
  // The window is [6, 7, 8]. Each push removes the front item, which the
  // callback has already visited, so every item pushed is visited.
  assert.deepStrictEqual(visited, [6, 7, 8, 16, 17, 18]);
}

{
  // Random pushes, clears and live iterators across capacities, checked
  // against a model that counts the absolute index of the front item.
  let seed = 7;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    return seed % n;
  };
  for (const capacity of [1, 2, 3, 7, 8, 9, 16, 100]) {
    const window = new SlidingWindow({ capacity });
    let model = [];
    let base = 0;
    let iterators = [];
    for (let step = 0; step < 3000; step++) {
      const op = random(20);
      if (op < 14) {
        const value = { step };
        assert.strictEqual(window.push(value), MathMin(model.length + 1, capacity));
        model.push(value);
        if (model.length > capacity) {
          model.shift();
          base++;
        }
      } else if (op === 14) {
        window.clear();
        base += model.length;
        model = [];
      } else if (op === 15) {
        if (iterators.length < 4) {
          iterators.push({ iterator: window.values(), next: base, done: false });
        }
      } else if (op === 16) {
        const index = random(capacity * 2 + 1) - capacity;
        assert.strictEqual(window.at(index), model.at(index));
      } else {
        for (const it of iterators) {
          const result = it.iterator.next();
          let index = it.next - base;
          if (index < 0) index = 0;
          if (it.done || index >= model.length) {
            it.done = true;
            assert.deepStrictEqual(result, { value: undefined, done: true });
          } else {
            it.next = base + index + 1;
            assert.strictEqual(result.done, false);
            assert.strictEqual(result.value, model[index]);
          }
        }
        iterators = iterators.filter((it) => !it.done);
      }
      assert.strictEqual(window.size, model.length);
    }
    assert.deepStrictEqual(window.toArray(), model);
    assert.deepStrictEqual([...window], model);
  }
}

{
  // The error of set() has the index that was passed.
  for (const Class of [RingBuffer, Float64RingBuffer]) {
    const ring = Class.from([1, 2]);
    assert.throws(() => ring.set(-5, 0), {
      code: 'ERR_OUT_OF_RANGE',
      message: /Received -5$/,
    });
    ring.set(-2, 3);
    assert.deepStrictEqual(ring.toArray(), [3, 2]);
  }
}
