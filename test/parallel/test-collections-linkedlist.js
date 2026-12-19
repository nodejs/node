// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/linkedlist is an experimental feature and might change at ' +
  'any time');

const { LinkedList } = require('node:collections/linkedlist');

assert.throws(() => require('collections/linkedlist'),
              { code: 'MODULE_NOT_FOUND' });

const invalidHandle = { code: 'ERR_INVALID_ARG_VALUE' };

{
  // Empty list.
  const list = new LinkedList();
  assert.strictEqual(list.size, 0);
  assert.strictEqual(list.first, undefined);
  assert.strictEqual(list.last, undefined);
  assert.strictEqual(list.pop(), undefined);
  assert.strictEqual(list.shift(), undefined);
  assert.deepStrictEqual([...list], []);
  assert.deepStrictEqual(list.toArray(), []);
  assert.strictEqual(Object.prototype.toString.call(list),
                     '[object LinkedList]');
}

{
  // Basic operations.
  const list = new LinkedList();
  const b = list.push('b');
  const a = list.unshift('a');
  const d = list.push('d');
  const c = list.insertBefore(d, 'c');
  const e = list.insertAfter(d, 'e');
  assert.deepStrictEqual(list.toArray(), ['a', 'b', 'c', 'd', 'e']);
  assert.strictEqual(list.size, 5);
  for (const handle of [a, b, c, d, e]) {
    assert.ok(Number.isSafeInteger(handle) && handle > 0);
  }
  assert.strictEqual(list.first, a);
  assert.strictEqual(list.last, e);
  assert.strictEqual(list.next(a), b);
  assert.strictEqual(list.next(e), undefined);
  assert.strictEqual(list.previous(b), a);
  assert.strictEqual(list.previous(a), undefined);
  assert.strictEqual(list.get(c), 'c');
  list.set(c, 'C');
  assert.strictEqual(list.get(c), 'C');
  assert.strictEqual(list.has(c), true);
  assert.strictEqual(list.remove(c), 'C');
  assert.strictEqual(list.has(c), false);
  assert.strictEqual(list.get(c), undefined);
  assert.strictEqual(list.remove(c), undefined);
  assert.strictEqual(list.size, 4);
  list.moveToFront(d);
  list.moveToBack(a);
  assert.deepStrictEqual(list.toArray(), ['d', 'b', 'e', 'a']);
  // Moving a node keeps its handle.
  assert.strictEqual(list.get(a), 'a');
  assert.strictEqual(list.first, d);
  list.moveToFront(d);
  list.moveToBack(a);
  assert.deepStrictEqual(list.toArray(), ['d', 'b', 'e', 'a']);
  assert.strictEqual(list.shift(), 'd');
  assert.strictEqual(list.pop(), 'a');
  assert.deepStrictEqual([...list.keys()], [b, e]);
}

{
  // A stale handle does not match the node that reuses its slot.
  const list = new LinkedList();
  const handle = list.push(1);
  list.remove(handle);
  const reused = list.push(2);
  assert.notStrictEqual(reused, handle);
  assert.strictEqual(list.has(handle), false);
  assert.strictEqual(list.get(handle), undefined);
  assert.strictEqual(list.remove(handle), undefined);
  assert.strictEqual(list.size, 1);
  assert.throws(() => list.set(handle, 0), invalidHandle);
  assert.throws(() => list.next(handle), invalidHandle);
  assert.throws(() => list.previous(handle), invalidHandle);
  assert.throws(() => list.insertBefore(handle, 0), invalidHandle);
  assert.throws(() => list.insertAfter(handle, 0), invalidHandle);
  assert.throws(() => list.moveToFront(handle), invalidHandle);
  assert.throws(() => list.moveToBack(handle), invalidHandle);
  // Many reuses of one slot keep producing distinct, safe handles.
  const seen = new Set([handle, reused]);
  let last = reused;
  for (let i = 0; i < 1000; i++) {
    list.remove(last);
    last = list.push(i);
    assert.ok(Number.isSafeInteger(last));
    assert.ok(!seen.has(last));
    seen.add(last);
  }
  // clear() invalidates all handles.
  list.clear();
  assert.strictEqual(list.has(last), false);
  assert.strictEqual(list.size, 0);
  assert.ok(!seen.has(list.push(0)));
}

{
  // Values that are not handles.
  const list = LinkedList.from([1, 2, 3]);
  for (const value of [0, -1, 1.5, NaN, Infinity, -Infinity, 2 ** 53,
                       '1', null, undefined, {}, 1n, -(2 ** 26)]) {
    assert.strictEqual(list.has(value), false);
    assert.strictEqual(list.get(value), undefined);
    assert.strictEqual(list.remove(value), undefined);
    assert.throws(() => list.set(value, 0), invalidHandle);
    assert.throws(() => list.next(value), invalidHandle);
  }
  // A number that names a free slot was never handed out.
  for (let i = 0; i < 64; i++) {
    for (let generation = 0; generation < 3; generation++) {
      const handle = generation * 2 ** 26 + i;
      if (handle === list.first || handle === list.last ||
          handle === list.next(list.first)) continue;
      assert.strictEqual(list.has(handle), false);
    }
  }
  assert.deepStrictEqual(list.toArray(), [1, 2, 3]);
}

{
  // Randomized model test against an array of [handle, value] pairs.
  let seed = 42;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
  const list = new LinkedList();
  const model = [];
  const removed = [];
  function check() {
    assert.strictEqual(list.size, model.length);
    assert.deepStrictEqual([...list.entries()], model);
    assert.strictEqual(list.first, model[0]?.[0]);
    assert.strictEqual(list.last, model.at(-1)?.[0]);
  }
  for (let i = 0; i < 5000; i++) {
    const op = random(12);
    const index = model.length > 0 ? random(model.length) : -1;
    const entry = model[index];
    switch (op) {
      case 0:
      case 1:
        model.push([list.push(i), i]);
        break;
      case 2:
        model.unshift([list.unshift(i), i]);
        break;
      case 3:
        if (entry) model.splice(index, 0, [list.insertBefore(entry[0], i), i]);
        break;
      case 4:
        if (entry) {
          model.splice(index + 1, 0, [list.insertAfter(entry[0], i), i]);
        }
        break;
      case 5:
        assert.strictEqual(list.pop(), model.pop()?.[1]);
        break;
      case 6:
        assert.strictEqual(list.shift(), model.shift()?.[1]);
        break;
      case 7:
        if (entry) {
          assert.strictEqual(list.remove(entry[0]), entry[1]);
          removed.push(entry[0]);
          model.splice(index, 1);
        }
        break;
      case 8:
        if (entry) {
          list.moveToFront(entry[0]);
          model.unshift(...model.splice(index, 1));
        }
        break;
      case 9:
        if (entry) {
          list.moveToBack(entry[0]);
          model.push(...model.splice(index, 1));
        }
        break;
      case 10:
        if (entry) {
          assert.strictEqual(list.get(entry[0]), entry[1]);
          assert.strictEqual(list.next(entry[0]), model[index + 1]?.[0]);
          assert.strictEqual(list.previous(entry[0]), model[index - 1]?.[0]);
          list.set(entry[0], -i);
          entry[1] = -i;
        }
        break;
      default:
        if (removed.length > 0) {
          assert.strictEqual(list.has(removed[random(removed.length)]), false);
        }
    }
    if (i % 100 === 0) check();
  }
  check();
}

{
  // keys(), values(), entries(), forEach() and inspect().
  const list = LinkedList.from([10, 20, 30]);
  const handles = [...list.keys()];
  assert.deepStrictEqual([...list.values()], [10, 20, 30]);
  assert.deepStrictEqual([...list.entries()],
                         [[handles[0], 10], [handles[1], 20], [handles[2], 30]]);
  assert.strictEqual(list[Symbol.iterator], list.values);
  const iterator = list.values();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object LinkedList Iterator]');
  assert.strictEqual(iterator[Symbol.iterator](), iterator);
  assert.deepStrictEqual(list.values().map((x) => x / 10).toArray(), [1, 2, 3]);
  const calls = [];
  const thisArg = {};
  list.forEach(function(value, handle, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, list);
    calls.push([value, handle]);
  }, thisArg);
  assert.deepStrictEqual(calls, [...list.entries()].map(([h, v]) => [v, h]));
  assert.throws(() => list.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

  assert.strictEqual(inspect(list), 'LinkedList(3) [ 10, 20, 30 ]');
  assert.strictEqual(inspect({ a: { b: list } }, { depth: 1 }),
                     '{ a: { b: [LinkedList] } }');
}

{
  // Iterators are live, like Map iterators.
  const list = LinkedList.from([1, 2, 3, 4, 5]);
  const iterator = list.entries();
  const [h1] = iterator.next().value;
  // Removing the current node continues with the node after it.
  list.remove(h1);
  assert.strictEqual(iterator.next().value[1], 2);
  // Removing nodes ahead skips them; inserting nodes ahead visits them.
  list.remove(list.next(list.first));
  list.push(6);
  // Inserting before the current node does not visit the new node.
  list.unshift(0);
  assert.deepStrictEqual([...list.values()], [0, 2, 4, 5, 6]);
  assert.strictEqual(iterator.next().value[1], 4);
  // Removing the current node and the node before it.
  const h4 = list.next(list.next(list.first));
  list.remove(list.previous(h4));
  list.remove(h4);
  assert.deepStrictEqual(iterator.toArray().map(([, v]) => v), [5, 6]);
  // An iterator that is done stays done.
  list.push(7);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

  // Removing every node while iterating, and pushing to slots that are
  // reused at once.
  const churn = LinkedList.from([1, 2, 3]);
  const visited = [];
  for (const [handle, value] of churn.entries()) {
    visited.push(value);
    churn.remove(handle);
    if (value < 6) churn.push(value + 3);
  }
  assert.deepStrictEqual(visited, [1, 2, 3, 4, 5, 6, 7, 8]);
  assert.strictEqual(churn.size, 0);

  // A node that is moved to the front is not visited again; a node that is
  // moved to the back is, as a Map key that is deleted and set again.
  const moved = LinkedList.from(['a', 'b', 'c']);
  const order = [];
  for (const [handle, value] of moved.entries()) {
    order.push(value);
    if (value === 'a') moved.moveToBack(handle);
    if (value === 'b') moved.moveToFront(handle);
  }
  assert.deepStrictEqual(order, ['a', 'b', 'c', 'a']);
  assert.deepStrictEqual(moved.toArray(), ['b', 'c', 'a']);

  // clear() during iteration: nodes pushed after it are visited.
  const cleared = LinkedList.from([1, 2, 3]);
  const clearedIterator = cleared.values();
  clearedIterator.next();
  cleared.clear();
  cleared.push(9);
  assert.deepStrictEqual([...clearedIterator], [9]);

  // forEach() follows the same rules.
  const each = LinkedList.from([1, 2, 3, 4]);
  const eachVisited = [];
  each.forEach((value, handle) => {
    eachVisited.push(value);
    each.remove(handle);
    if (value === 1) each.remove(each.first);
    if (value === 3) each.push(5);
  });
  assert.deepStrictEqual(eachVisited, [1, 3, 4, 5]);
  assert.strictEqual(each.size, 0);

  // Several iterators at different positions.
  const multi = LinkedList.from([1, 2, 3, 4]);
  const one = multi.entries();
  const two = multi.entries();
  one.next();
  two.next();
  const [h2] = two.next().value;
  multi.remove(multi.first);
  multi.remove(h2);
  assert.deepStrictEqual(one.toArray().map(([, v]) => v), [3, 4]);
  assert.deepStrictEqual(two.toArray().map(([, v]) => v), [3, 4]);

  // return() closes an iterator, as break in for...of does.
  const closing = LinkedList.from([1, 2, 3]);
  for (const value of closing) {
    if (value === 2) break;
  }
  const returned = closing.values();
  returned.next();
  assert.deepStrictEqual(returned.return(), { value: undefined, done: true });
  assert.deepStrictEqual(returned.next(), { value: undefined, done: true });
}

{
  // A paused iterator keeps its position across many changes, up to the size
  // of the log, and throws when it can no longer find it.
  const list = LinkedList.from([1, 2]);
  const iterator = list.values();
  assert.strictEqual(iterator.next().value, 1);
  for (let i = 0; i < 8000; i++) list.remove(list.push(i));
  assert.strictEqual(iterator.next().value, 2);
  for (let i = 0; i < 9000; i++) list.remove(list.push(i));
  assert.throws(() => iterator.next(), { code: 'ERR_INVALID_STATE' });

  // Other iterators are not affected.
  assert.deepStrictEqual([...list], [1, 2]);
}

{
  // Growth to many nodes, removal from the middle, and slot reuse.
  const list = new LinkedList();
  const handles = [];
  for (let i = 0; i < 10000; i++) handles.push(list.push(i));
  for (let i = 0; i < 10000; i += 2) assert.strictEqual(list.remove(handles[i]), i);
  assert.strictEqual(list.size, 5000);
  for (let i = 0; i < 5000; i++) list.unshift(-i);
  assert.strictEqual(list.size, 10000);
  const values = list.toArray();
  assert.strictEqual(values[0], -4999);
  assert.strictEqual(values[5000], 1);
  assert.strictEqual(values[9999], 9999);
}

{
  // The list holds any value, and releases removed values.
  const list = new LinkedList();
  const object = {};
  const handle = list.push(object);
  list.push(undefined);
  assert.strictEqual(list.get(handle), object);
  assert.strictEqual(list.has(list.last), true);
  assert.strictEqual(list.get(list.last), undefined);
}

{
  // clear() after a large list: the handles from before it stay invalid when
  // their slots are used again, and the list works as a new one.
  const list = new LinkedList();
  const old = [];
  for (let i = 0; i < 1000; i++) old.push(list.push(i));
  for (let i = 0; i < 1000; i += 2) list.remove(old[i]);
  list.clear();
  assert.strictEqual(list.size, 0);
  const fresh = [];
  for (let i = 1; i <= 1500; i++) fresh.push(list.push(-i));
  for (const handle of old) {
    assert.strictEqual(list.has(handle), false);
    assert.strictEqual(list.get(handle), undefined);
  }
  assert.strictEqual(new Set([...old, ...fresh]).size,
                     old.length + fresh.length);
  assert.deepStrictEqual(list.toArray(), fresh.map((handle, i) => -i - 1));
  assert.deepStrictEqual([...list.keys()], fresh);
  for (let round = 0; round < 3; round++) {
    list.clear();
    const handle = list.push(round);
    assert.deepStrictEqual([...list.keys()], [handle]);
    assert.strictEqual(fresh.includes(handle), false);
  }
}
