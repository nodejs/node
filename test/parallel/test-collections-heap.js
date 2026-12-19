// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/heap is an experimental feature and might change at ' +
  'any time');

const {
  Float64PriorityQueue,
  IndexedPriorityQueue,
  PriorityQueue,
} = require('node:collections/heap');

assert.throws(() => require('collections/heap'),
              { code: 'MODULE_NOT_FOUND' });

let seed = 1;
function random() {
  seed = (seed * 1103515245 + 12345) >>> 0;
  return seed / 2 ** 32;
}

function drainAll(queue) {
  const values = [];
  while (queue.size > 0) values.push(queue.pop());
  return values;
}

const ascending = (a, b) => a - b;
const descending = (a, b) => b - a;

for (const Queue of [PriorityQueue, Float64PriorityQueue]) {
  const name = Queue.name;

  {
    // Empty queue.
    const queue = new Queue();
    assert.strictEqual(queue.size, 0);
    assert.strictEqual(queue.pop(), undefined);
    assert.strictEqual(queue.peek(), undefined);
    assert.deepStrictEqual([...queue], []);
    assert.deepStrictEqual([...queue.drain()], []);
    assert.deepStrictEqual(queue.toArray(), []);
    assert.strictEqual(Object.prototype.toString.call(queue),
                       `[object ${name}]`);
  }

  {
    // Randomized model test against a sorted array.
    const queue = new Queue();
    const model = [];
    for (let i = 0; i < 5000; i++) {
      const value = Math.floor(random() * 1000) - 500;
      const r = random();
      if (r < 0.45) {
        model.push(value);
        assert.strictEqual(queue.push(value), model.length);
      } else if (r < 0.75) {
        model.sort(ascending);
        assert.strictEqual(queue.pop(), model.shift());
      } else if (r < 0.85) {
        model.push(value);
        model.sort(ascending);
        assert.strictEqual(queue.pushPop(value), model.shift());
      } else if (r < 0.95) {
        model.sort(ascending);
        const first = model.shift();
        model.push(value);
        assert.strictEqual(queue.replace(value), first);
      } else {
        model.sort(ascending);
        assert.strictEqual(queue.peek(), model[0]);
      }
      assert.strictEqual(queue.size, model.length);
    }
    model.sort(ascending);
    assert.deepStrictEqual(queue.toArray().sort(ascending), model);
    assert.deepStrictEqual([...queue].sort(ascending), model);
    assert.deepStrictEqual(drainAll(queue), model);
  }

  {
    // from() heapifies, and pushPop() and replace() on an empty queue.
    for (const length of [0, 1, 2, 5, 17, 100, 1000]) {
      const input = Array.from({ length }, () => Math.floor(random() * 100));
      const sorted = [...input].sort(ascending);
      assert.deepStrictEqual(drainAll(Queue.from(input)), sorted);
      // From an iterable that is not an Array.
      assert.deepStrictEqual(drainAll(Queue.from(new Set(input))),
                             [...new Set(sorted)]);
    }
    const queue = new Queue();
    assert.strictEqual(queue.pushPop(1), 1);
    assert.strictEqual(queue.size, 0);
    assert.strictEqual(queue.replace(1), undefined);
    assert.strictEqual(queue.size, 1);
    assert.strictEqual(queue.pushPop(0), 0);
    assert.strictEqual(queue.pushPop(2), 1);
    assert.strictEqual(queue.peek(), 2);
  }

  {
    // Infinity, -0 and clear().
    const queue = Queue.from([Infinity, -Infinity, 0, -0, 1]);
    assert.strictEqual(queue.pop(), -Infinity);
    const zeros = [queue.pop(), queue.pop()];
    assert.ok(zeros.includes(0) && zeros.some((zero) => Object.is(zero, -0)));
    assert.strictEqual(queue.pop(), 1);
    assert.strictEqual(queue.pop(), Infinity);
    queue.push(3);
    queue.clear();
    assert.strictEqual(queue.size, 0);
    assert.strictEqual(queue.pop(), undefined);
    queue.push(4);
    assert.deepStrictEqual(queue.toArray(), [4]);
  }

  {
    // NaN and values that are not numbers are rejected.
    const queue = new Queue();
    for (const method of ['push', 'pushPop', 'replace']) {
      assert.throws(() => queue[method](NaN), { code: 'ERR_INVALID_ARG_VALUE' });
      assert.throws(() => queue[method]({}), { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => queue[method](undefined),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
    assert.throws(() => Queue.from([1, NaN]), { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => Queue.from([1, null]), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(queue.size, 0);
    assert.throws(() => new Queue(null), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  {
    // values(), forEach() and drain().
    const queue = Queue.from([3, 1, 2]);
    assert.strictEqual(queue[Symbol.iterator], queue.values);
    const iterator = queue.values();
    assert.strictEqual(iterator[Symbol.iterator](), iterator);
    assert.match(Object.prototype.toString.call(iterator),
                 /^\[object PriorityQueue Iterator\]$/);
    assert.deepStrictEqual(queue.values().map((x) => x * 2).toArray()
                             .sort(ascending), [2, 4, 6]);
    const calls = [];
    const thisArg = {};
    queue.forEach(function(value, key, target) {
      assert.strictEqual(this, thisArg);
      assert.strictEqual(key, value);
      assert.strictEqual(target, queue);
      calls.push(value);
    }, thisArg);
    assert.deepStrictEqual(calls.sort(ascending), [1, 2, 3]);
    assert.throws(() => queue.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

    // Iterators that are done stay done.
    const done = queue.values();
    assert.strictEqual([...done].length, 3);
    queue.push(4);
    assert.deepStrictEqual(done.next(), { value: undefined, done: true });

    // values() and forEach() throw when the queue is modified.
    const modified = queue.values();
    modified.next();
    queue.push(5);
    assert.throws(() => modified.next(), { code: 'ERR_INVALID_STATE' });
    assert.throws(() => queue.forEach(() => queue.pop()),
                  { code: 'ERR_INVALID_STATE' });
    const unchanged = queue.values();
    unchanged.next();
    queue.peek();
    queue.pushPop(-100); // Returns its argument without changing the queue.
    assert.strictEqual(unchanged.next().done, false);

    // drain() pops in priority order, and is live.
    const draining = Queue.from([5, 1, 3]);
    const drained = [];
    for (const value of draining.drain()) {
      drained.push(value);
      if (value === 1) draining.push(2);
      if (value === 3) draining.push(4);
    }
    assert.deepStrictEqual(drained, [1, 2, 3, 4, 5]);
    assert.strictEqual(draining.size, 0);
    const drain = draining.drain();
    assert.strictEqual(drain.next().done, true);
    draining.push(1);
    assert.strictEqual(drain.next().done, true);
    assert.deepStrictEqual(Queue.from([3, 1, 2]).drain().take(2).toArray(),
                           [1, 2]);
  }

  {
    // inspect() shows the items in priority order.
    const queue = Queue.from([3, 1, 2]);
    assert.strictEqual(inspect(queue), `${name}(3) [ 1, 2, 3 ]`);
    assert.strictEqual(inspect({ a: { b: queue } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
  }
}

{
  // The natural order of PriorityQueue: numbers and bigints compare
  // numerically, then strings by code units.
  const values = ['b', 3, 2n, 'a', -1, '10', 2.5, 1n, 'B', -Infinity];
  const queue = PriorityQueue.from(values);
  assert.deepStrictEqual([...queue.drain()],
                         [-Infinity, -1, 1n, 2n, 2.5, 3, '10', 'B', 'a', 'b']);
  for (const value of [null, undefined, {}, [], Symbol(), true, () => {}]) {
    assert.throws(() => queue.push(value), { code: 'ERR_INVALID_ARG_TYPE' });
  }
}

{
  // Randomized model test of the natural order with mixed types.
  const naturalCompare = (a, b) => {
    const aString = typeof a === 'string';
    const bString = typeof b === 'string';
    if (aString !== bString) return aString ? 1 : -1;
    return a < b ? -1 : (b < a ? 1 : 0);
  };
  const randomValue = () => {
    const n = Math.floor(random() * 50) - 25;
    const r = random();
    if (r < 0.4) return n;
    if (r < 0.6) return n + 0.5;
    if (r < 0.8) return BigInt(n);
    return String.fromCharCode(65 + Math.floor(random() * 40));
  };
  const queue = new PriorityQueue();
  const model = [];
  for (let i = 0; i < 3000; i++) {
    if (random() < 0.55) {
      const value = randomValue();
      model.push(value);
      queue.push(value);
    } else {
      model.sort(naturalCompare);
      const expected = model.shift();
      const actual = queue.pop();
      // Equal numbers and bigints (such as 1 and 1n) can come out in either
      // order.
      assert.strictEqual(naturalCompare(actual, expected), 0);
      if (actual !== expected) model[model.indexOf(actual)] = expected;
    }
  }
  model.sort(naturalCompare);
  const drained = [...queue.drain()];
  assert.strictEqual(drained.length, model.length);
  for (let i = 0; i < model.length; i++) {
    assert.strictEqual(naturalCompare(drained[i], model[i]), 0);
  }
}

{
  // PriorityQueue with a comparator holds any value.
  const byPriority = (a, b) => a.priority - b.priority;
  const queue = new PriorityQueue({ compare: byPriority });
  const items = Array.from({ length: 50 },
                           (_, i) => ({ priority: (i * 37) % 50 }));
  for (const item of items) queue.push(item);
  queue.push({ priority: -1 });
  assert.strictEqual(queue.pop().priority, -1);
  const drained = [...queue.drain()];
  assert.deepStrictEqual(drained.map((item) => item.priority),
                         Array.from({ length: 50 }, (_, i) => i));
  // A max-heap.
  assert.deepStrictEqual(
    [...PriorityQueue.from([1, 3, 2], { compare: descending }).drain()],
    [3, 2, 1]);
  // Equal items.
  assert.deepStrictEqual(
    [...PriorityQueue.from([2, 1, 2, 1, 2], { compare: ascending }).drain()],
    [1, 1, 2, 2, 2]);
  assert.throws(() => new PriorityQueue({ compare: 1 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  // With a comparator, values are not validated.
  const any = new PriorityQueue({ compare: () => 0 });
  any.push(undefined);
  any.push(null);
  assert.strictEqual(any.size, 2);
}

{
  // When the comparator throws, the queue holds the items it would hold if
  // the operation had completed, possibly out of order.
  let fail = false;
  const compare = (a, b) => {
    if (fail) throw new Error('boom');
    return a - b;
  };
  const queue = PriorityQueue.from([5, 3, 8, 1, 9, 2, 7], { compare });
  fail = true;
  assert.throws(() => queue.push(0), { message: 'boom' });
  assert.strictEqual(queue.size, 8);
  assert.deepStrictEqual(queue.toArray().sort(ascending),
                         [0, 1, 2, 3, 5, 7, 8, 9]);
  assert.throws(() => queue.pop(), { message: 'boom' });
  assert.strictEqual(queue.size, 7);
  assert.throws(() => queue.replace(4), { message: 'boom' });
  assert.strictEqual(queue.size, 7);
  fail = false;
  const values = queue.toArray();
  assert.strictEqual(new Set(values).size, 7);
  assert.ok(values.includes(4));
  assert.ok(values.every((value) => typeof value === 'number'));
  // inspect() falls back to the internal order.
  fail = true;
  assert.match(inspect(queue), /^PriorityQueue\(\d\) \[/);
}

{
  // As with Array.prototype.sort, a comparator that changes the queue makes
  // no entry get lost or duplicated, and the queue stays ordered afterwards.
  let action;
  const queue = new PriorityQueue({
    compare(a, b) {
      if (action !== undefined) {
        const run = action;
        action = undefined;
        run(queue);
      }
      return a - b;
    },
  });
  for (const v of [10, 20, 30, 40, 50]) queue.push(v);

  action = (q) => q.push(100);
  queue.push(25);
  assert.strictEqual(queue.size, 7);

  action = (q) => q.push(5);
  assert.strictEqual(queue.pop(), 10);
  assert.strictEqual(queue.size, 7);

  assert.deepStrictEqual([...queue.drain()], [5, 20, 25, 30, 40, 50, 100]);
}

{
  // The same for all operations, with a change at any of the comparisons.
  let seed = 1;
  const random = (n) => {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0;
    return (seed >>> 8) % n;
  };
  let countdown = 0;
  let items; // The items that the queue must hold.
  let queue;
  function take(item) {
    if (item === undefined) return;
    const index = items.indexOf(item);
    assert.notStrictEqual(index, -1);
    items.splice(index, 1);
  }
  const operations = [
    () => {
      const value = { priority: random(50) };
      items.push(value);
      queue.push(value);
    },
    () => take(queue.pop()),
    () => {
      const value = { priority: random(50) };
      items.push(value);
      take(queue.pushPop(value));
    },
    () => {
      const value = { priority: random(50) };
      items.push(value);
      take(queue.replace(value));
    },
    () => {
      // An operation that is in progress can hold an item that it returns.
      while (queue.size > 0) take(queue.pop());
    },
  ];
  const compare = (a, b) => {
    if (countdown > 0 && --countdown === 0) operations[random(5)]();
    return a.priority - b.priority;
  };
  for (let round = 0; round < 4000; round++) {
    items = [];
    queue = new PriorityQueue({
      compare,
      ties: round % 2 ? 'fifo' : 'unspecified',
    });
    for (let i = random(40); i > 0; i--) operations[0]();
    for (let i = 0; i < 5; i++) {
      countdown = random(12);
      operations[random(4)]();
      countdown = 0;
      assert.strictEqual(queue.size, items.length);
      assert.deepStrictEqual(new Set(queue), new Set(items));
    }
    assert.deepStrictEqual(
      [...queue.drain()].map(({ priority }) => priority),
      items.map(({ priority }) => priority).sort((a, b) => a - b));
  }
}

{
  // A comparator that always changes the queue.
  let changing = false;
  let added = 0;
  const queue = PriorityQueue.from([1, 2, 3, 4, 5, 6], {
    compare(a, b) {
      if (changing) {
        changing = false;
        queue.push(10);
        added++;
        changing = true;
      }
      return a - b;
    },
  });
  changing = true;
  assert.throws(() => queue.pop(), { code: 'ERR_INVALID_STATE' });
  changing = false;
  assert.ok(added > 0);
  assert.strictEqual(queue.size, 5 + added);
  assert.deepStrictEqual(new Set(queue), new Set([2, 3, 4, 5, 6, 10]));
}

{
  // With ties: 'fifo', equal items come out in the order they were added.
  // Randomized model test of all operations, with many equal items.
  const compare = (a, b) => a.priority - b.priority;
  let id = 0;
  // Infinity - Infinity is NaN, which means equal, as for
  // Array.prototype.sort().
  const item = () => {
    const priority = Math.floor(random() * 6);
    return { priority: priority === 5 ? Infinity : priority, id: id++ };
  };
  for (let round = 0; round < 200; round++) {
    const model = Array.from({ length: round % 40 }, item);
    const queue = PriorityQueue.from(round % 2 ? model : new Set(model),
                                     { compare, ties: 'fifo' });
    // Array.prototype.sort() is stable, and new items are added at the end.
    const take = () => model.sort(compare).shift();
    for (let i = 0; i < 200; i++) {
      const r = random();
      const value = item();
      if (r < 0.4) {
        model.push(value);
        assert.strictEqual(queue.push(value), model.length);
      } else if (r < 0.75) {
        assert.strictEqual(queue.pop(), take());
      } else if (r < 0.87) {
        model.push(value);
        assert.strictEqual(queue.pushPop(value), take());
      } else if (r < 0.995) {
        const first = take();
        model.push(value);
        assert.strictEqual(queue.replace(value), first);
      } else {
        queue.clear();
        model.length = 0;
      }
      assert.strictEqual(queue.size, model.length);
    }
    model.sort(compare);
    assert.strictEqual(
      inspect(queue, { maxArrayLength: null, breakLength: Infinity }),
      `PriorityQueue(${model.length}) ` +
      inspect(model, { maxArrayLength: null, breakLength: Infinity }));
    const drained = [...queue.drain()];
    assert.strictEqual(drained.length, model.length);
    drained.forEach((value, i) => assert.strictEqual(value, model[i]));
  }
}

{
  // ties: 'fifo' in the natural order, where 1 and 1n are equal.
  const values = [1n, 2, 1, 'a', 2n, 1n, 1, 2];
  const sorted = [1n, 1, 1n, 1, 2, 2n, 2, 'a'];
  const queue = new PriorityQueue({ ties: 'fifo' });
  for (const value of values) queue.push(value);
  assert.deepStrictEqual([...queue.drain()], sorted);
  assert.deepStrictEqual(
    [...PriorityQueue.from(values, { ties: 'fifo' }).drain()], sorted);
  assert.throws(() => queue.push(NaN), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => queue.push({}), { code: 'ERR_INVALID_ARG_TYPE' });
  queue.push(1);
  assert.strictEqual(queue.pushPop(1n), 1);
  assert.strictEqual(queue.replace(1), 1n);
  assert.strictEqual(queue.pop(), 1);
}

{
  // Equal items stay in order when the comparator throws or modifies the
  // queue.
  let action;
  const queue = new PriorityQueue({
    compare(a, b) {
      const run = action;
      action = undefined;
      run?.();
      return a.priority - b.priority;
    },
    ties: 'fifo',
  });
  for (let id = 0; id < 20; id++) queue.push({ priority: id % 2, id });
  action = () => queue.push({ priority: 0, id: 21 });
  queue.push({ priority: 0, id: 20 });
  action = () => queue.push({ priority: 1, id: 22 });
  assert.strictEqual(queue.pop().id, 0);
  // The item is added at the end, where it belongs, before the error.
  action = () => { throw new Error('boom'); };
  assert.throws(() => queue.push({ priority: 2, id: 23 }),
                { message: 'boom' });
  assert.deepStrictEqual(
    [...queue.drain()].map(({ id }) => id),
    [2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 21,
     1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 22, 23]);
}

{
  // The ties option.
  assert.strictEqual(new PriorityQueue({ ties: 'unspecified' }).size, 0);
  assert.strictEqual(new PriorityQueue({ ties: undefined }).size, 0);
  for (const ties of ['lifo', true, null, 1]) {
    assert.throws(() => new PriorityQueue({ ties }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }
}

{
  // Float64PriorityQueue in descending order.
  const queue = new Float64PriorityQueue({ order: 'descending' });
  for (const value of [3, -1, 5, 1, 0, -2]) queue.push(value);
  assert.strictEqual(queue.peek(), 5);
  assert.strictEqual(queue.pushPop(4), 5);
  assert.strictEqual(queue.pushPop(10), 10);
  assert.strictEqual(queue.replace(-5), 4);
  assert.deepStrictEqual(queue.toArray().sort(descending),
                         [3, 1, 0, -1, -2, -5]);
  assert.deepStrictEqual([...queue.toFloat64Array()].sort(descending),
                         [3, 1, 0, -1, -2, -5]);
  assert.strictEqual(inspect(queue),
                     'Float64PriorityQueue(6) [ 3, 1, 0, -1, -2, -5 ]');
  const drained = [...queue.drain()];
  assert.deepStrictEqual(drained, [3, 1, 0, -1, -2, -5]);
  assert.deepStrictEqual(
    [...Float64PriorityQueue.from([1, 3, 2], { order: 'descending' }).drain()],
    [3, 2, 1]);
  assert.throws(() => new Float64PriorityQueue({ order: 'up' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => queue.push(1n), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => queue.push('1'), { code: 'ERR_INVALID_ARG_TYPE' });

  // Growth beyond the initial capacity, and toFloat64Array() is a copy.
  const big = new Float64PriorityQueue();
  for (let i = 1000; i > 0; i--) big.push(i);
  const array = big.toFloat64Array();
  assert.ok(array instanceof Float64Array);
  assert.strictEqual(array.length, 1000);
  array[0] = -1;
  assert.strictEqual(big.peek(), 1);
  assert.deepStrictEqual(drainAll(big),
                         Array.from({ length: 1000 }, (_, i) => i + 1));
}

// IndexedPriorityQueue

{
  // Empty queue.
  const queue = new IndexedPriorityQueue();
  assert.strictEqual(queue.size, 0);
  assert.strictEqual(queue.pop(), undefined);
  assert.strictEqual(queue.peek(), undefined);
  assert.strictEqual(queue.peekPriority(), undefined);
  assert.strictEqual(queue.get('a'), undefined);
  assert.strictEqual(queue.has('a'), false);
  assert.strictEqual(queue.delete('a'), false);
  assert.deepStrictEqual([...queue], []);
  assert.strictEqual(Object.prototype.toString.call(queue),
                     '[object IndexedPriorityQueue]');
}

{
  // Randomized model test against a Map.
  for (const order of ['ascending', 'descending']) {
    const queue = new IndexedPriorityQueue({ order });
    const model = new Map();
    const better = order === 'ascending' ?
      (a, b) => a < b : (a, b) => a > b;
    const first = () => {
      let best;
      for (const [key, priority] of model) {
        if (best === undefined || better(priority, model.get(best))) {
          best = key;
        }
      }
      return best;
    };
    for (let i = 0; i < 6000; i++) {
      const key = Math.floor(random() * 300);
      const priority = Math.floor(random() * 1000);
      const r = random();
      if (r < 0.5) {
        assert.strictEqual(queue.set(key, priority), queue);
        model.set(key, priority);
      } else if (r < 0.65) {
        assert.strictEqual(queue.delete(key), model.delete(key));
      } else if (r < 0.85) {
        const expected = first();
        const expectedPriority = model.get(expected);
        assert.strictEqual(queue.peekPriority(), expectedPriority);
        const popped = queue.pop();
        // Keys with equal priorities can come out in any order.
        assert.strictEqual(model.get(popped), expectedPriority);
        model.delete(popped);
      } else {
        assert.strictEqual(queue.get(key), model.get(key));
        assert.strictEqual(queue.has(key), model.has(key));
      }
      assert.strictEqual(queue.size, model.size);
    }
    const sortedEntries = (entries) =>
      [...entries].sort((a, b) => a[0] - b[0]);
    assert.deepStrictEqual(sortedEntries(queue.entries()),
                           sortedEntries(model.entries()));
    const drained = [...queue.drain()];
    assert.strictEqual(drained.length, model.size);
    for (let i = 1; i < drained.length; i++) {
      assert.ok(!better(drained[i][1], drained[i - 1][1]));
    }
    for (const [key, priority] of drained) {
      assert.strictEqual(model.get(key), priority);
    }
    assert.strictEqual(queue.size, 0);
  }
}

{
  // Keys use SameValueZero; set() updates in both directions.
  const object = {};
  const queue = new IndexedPriorityQueue();
  queue.set(NaN, 5).set(-0, 3).set(object, 4).set('x', 1);
  assert.strictEqual(queue.get(NaN), 5);
  assert.strictEqual(queue.get(0), 3);
  assert.strictEqual(queue.has(+0), true);
  queue.set(0, 2);
  assert.strictEqual(queue.size, 4);
  queue.set(NaN, 0); // Decrease.
  assert.strictEqual(queue.peek(), NaN);
  queue.set(NaN, 10); // Increase.
  assert.strictEqual(queue.peek(), 'x');
  queue.set('x', 1); // Unchanged.
  assert.strictEqual(queue.peekPriority(), 1);
  assert.deepStrictEqual([...queue.drain()],
                         [['x', 1], [0, 2], [object, 4], [NaN, 10]]);
  assert.throws(() => queue.set('a', NaN), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => queue.set('a', '1'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => queue.set('a'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(queue.size, 0);
}

{
  // from() takes entries, and the last priority wins.
  const queue = IndexedPriorityQueue.from(
    [['a', 3], ['b', 1], ['a', 0], ['c', 2]]);
  assert.strictEqual(queue.size, 3);
  assert.deepStrictEqual([...queue.drain()], [['a', 0], ['b', 1], ['c', 2]]);
  const large = IndexedPriorityQueue.from(
    Array.from({ length: 500 }, (_, i) => [`k${i}`, (i * 7919) % 500]),
    { order: 'descending' });
  assert.strictEqual(large.peekPriority(), 499);
  assert.deepStrictEqual([...large.drain()].map((entry) => entry[1]),
                         Array.from({ length: 500 }, (_, i) => 499 - i));
  assert.throws(() => IndexedPriorityQueue.from([1]),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => IndexedPriorityQueue.from([['a', 'b']]),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => IndexedPriorityQueue.from([], { order: 1 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

{
  // Slots are reused after delete() and pop(), and clear() resets.
  const queue = new IndexedPriorityQueue();
  for (let round = 0; round < 3; round++) {
    for (let i = 0; i < 100; i++) queue.set(i, 100 - i);
    for (let i = 0; i < 100; i += 2) queue.delete(i);
    for (let i = 1; i < 100; i += 2) {
      assert.strictEqual(queue.get(i), 100 - i);
    }
    assert.strictEqual(queue.pop(), 99);
    while (queue.size > 0) queue.pop();
  }
  queue.set('a', 1);
  queue.clear();
  assert.strictEqual(queue.size, 0);
  assert.strictEqual(queue.has('a'), false);
  queue.set('b', 2);
  assert.deepStrictEqual([...queue], [['b', 2]]);
}

{
  // Iteration.
  const queue = IndexedPriorityQueue.from([['a', 2], ['b', 1], ['c', 3]]);
  assert.strictEqual(queue[Symbol.iterator], queue.entries);
  assert.deepStrictEqual([...queue.keys()].sort(), ['a', 'b', 'c']);
  assert.deepStrictEqual([...queue.values()].sort(), [1, 2, 3]);
  assert.deepStrictEqual([...queue.entries()].sort(),
                         [['a', 2], ['b', 1], ['c', 3]]);
  const calls = [];
  const thisArg = {};
  queue.forEach(function(priority, key, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, queue);
    calls.push([key, priority]);
  }, thisArg);
  assert.deepStrictEqual(calls.sort(), [['a', 2], ['b', 1], ['c', 3]]);
  const keys = queue.keys();
  keys.next();
  queue.set('a', 0);
  assert.throws(() => keys.next(), { code: 'ERR_INVALID_STATE' });
  assert.throws(() => queue.forEach(() => queue.delete('c')),
                { code: 'ERR_INVALID_STATE' });
  const unchanged = queue.keys();
  unchanged.next();
  queue.get('a');
  queue.has('b');
  queue.delete('missing');
  assert.strictEqual(unchanged.next().done, false);

  // drain() is live.
  const drained = [];
  const live = IndexedPriorityQueue.from([['a', 1], ['b', 5]]);
  for (const [key, priority] of live.drain()) {
    drained.push(key);
    if (key === 'a') live.set('c', 3);
    if (key === 'c') live.set('b', 4);
    assert.strictEqual(typeof priority, 'number');
  }
  assert.deepStrictEqual(drained, ['a', 'c', 'b']);

  // inspect() shows entries in priority order.
  assert.strictEqual(
    inspect(IndexedPriorityQueue.from([['a', 2], ['b', 1]])),
    "IndexedPriorityQueue(2) [ [ 'b', 1 ], [ 'a', 2 ] ]");
  assert.strictEqual(
    inspect(IndexedPriorityQueue.from([['a', 2], ['b', 1]],
                                      { order: 'descending' })),
    "IndexedPriorityQueue(2) [ [ 'a', 2 ], [ 'b', 1 ] ]");
  assert.strictEqual(
    inspect({ a: { b: queue } }, { depth: 1 }),
    '{ a: { b: [IndexedPriorityQueue] } }');
}

{
  // Dijkstra's algorithm with decrease-key.
  const edges = {
    a: [['b', 7], ['c', 9], ['f', 14]],
    b: [['a', 7], ['c', 10], ['d', 15]],
    c: [['a', 9], ['b', 10], ['d', 11], ['f', 2]],
    d: [['b', 15], ['c', 11], ['e', 6]],
    e: [['d', 6], ['f', 9]],
    f: [['a', 14], ['c', 2], ['e', 9]],
  };
  const distance = new Map();
  const queue = new IndexedPriorityQueue();
  queue.set('a', 0);
  while (queue.size > 0) {
    const d = queue.peekPriority();
    const node = queue.pop();
    distance.set(node, d);
    for (const [next, weight] of edges[node]) {
      if (distance.has(next)) continue;
      const current = queue.get(next);
      if (current === undefined || d + weight < current) {
        queue.set(next, d + weight);
      }
    }
  }
  assert.deepStrictEqual(Object.fromEntries(distance),
                         { a: 0, b: 7, c: 9, f: 11, d: 20, e: 20 });
}
