// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { setImmediate } = require('node:timers/promises');
const { inspect } = require('node:util');
const { setFlagsFromString } = require('node:v8');
const { runInNewContext } = require('node:vm');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/cache is an experimental feature and might change at ' +
  'any time');

const { LRUCache, SieveCache } = require('node:collections/cache');

assert.throws(() => require('collections/cache'),
              { code: 'MODULE_NOT_FOUND' });

// Waits synchronously, so that ttl tests do not depend on timers.
function sleep(ms) {
  const end = performance.now() + ms;
  while (performance.now() < end);
}

function recorder() {
  const log = [];
  const onEvict = (value, key, reason) => log.push([key, value, reason]);
  return { log, onEvict };
}

for (const Cache of [LRUCache, SieveCache]) {
  const name = Cache.name;

  {
    // Basic operations.
    const cache = new Cache({ capacity: 4 });
    assert.strictEqual(cache.size, 0);
    assert.strictEqual(cache.capacity, 4);
    assert.strictEqual(cache.get('a'), undefined);
    assert.strictEqual(cache.peek('a'), undefined);
    assert.strictEqual(cache.has('a'), false);
    assert.strictEqual(cache.delete('a'), false);
    assert.strictEqual(cache.set('a', 1), cache);
    cache.set('b', 2).set('c', undefined);
    assert.strictEqual(cache.size, 3);
    assert.strictEqual(cache.get('a'), 1);
    assert.strictEqual(cache.peek('b'), 2);
    assert.strictEqual(cache.has('c'), true);
    assert.strictEqual(cache.get('c'), undefined);
    cache.set('a', 10);
    assert.strictEqual(cache.get('a'), 10);
    assert.strictEqual(cache.size, 3);
    assert.strictEqual(cache.delete('b'), true);
    assert.strictEqual(cache.has('b'), false);
    assert.strictEqual(cache.size, 2);
    cache.clear();
    assert.strictEqual(cache.size, 0);
    assert.deepStrictEqual([...cache], []);
    cache.clear();
    cache.set('x', 1);
    assert.deepStrictEqual([...cache], [['x', 1]]);
    assert.strictEqual(Object.prototype.toString.call(cache),
                       `[object ${name}]`);
  }

  {
    // Keys are compared with SameValueZero.
    const cache = new Cache({ capacity: 4 });
    const object = {};
    cache.set(NaN, 'nan').set(-0, 'zero').set(object, 'object');
    assert.strictEqual(cache.get(NaN), 'nan');
    assert.strictEqual(cache.get(0), 'zero');
    assert.strictEqual(cache.get(-0), 'zero');
    assert.strictEqual(cache.get({}), undefined);
    assert.strictEqual(cache.get(object), 'object');
    assert.strictEqual(cache.get('0'), undefined);
    // -0 is normalized to +0, as in a Map.
    assert.ok(Object.is([...cache.keys()].find((k) => k === 0), 0));
  }

  {
    // Capacity 1.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 1, onEvict });
    cache.set('a', 1);
    cache.get('a');
    cache.set('b', 2);
    assert.deepStrictEqual([...cache], [['b', 2]]);
    assert.deepStrictEqual(log, [['a', 1, 'evict']]);
  }

  {
    // Option validation.
    assert.throws(() => new Cache(), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Cache(null), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Cache({}), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Cache({ capacity: 0 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Cache({ capacity: 1.5 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Cache({ capacity: Infinity }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Cache({ capacity: 2 ** 30 + 1 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Cache({ capacity: '1' }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    for (const ttl of [0, -1, NaN]) {
      assert.throws(() => new Cache({ capacity: 1, ttl }),
                    { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.throws(() => new Cache({ capacity: 1, ttl: '1' }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Cache({ capacity: 1, onEvict: 1 }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    const cache = new Cache({ capacity: 1 });
    assert.throws(() => cache.set('a', 1, null),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => cache.set('a', 1, { ttl: 0 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => cache.set('a', 1, { ttl: 'x' }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(cache.size, 0);
    assert.throws(() => cache.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
    // Large capacities do not allocate up front.
    new Cache({ capacity: 2 ** 30 }).set(1, 1);
  }

  {
    // onEvict reasons.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 2, onEvict });
    cache.set('a', 1).set('b', 2);
    cache.set('a', 1);  // Same value: not a replacement.
    cache.set('a', NaN);
    cache.set('a', NaN);
    cache.set('a', 3);
    assert.deepStrictEqual(log, [['a', 1, 'set'], ['a', NaN, 'set']]);
    log.length = 0;
    cache.delete('a');
    cache.delete('a');
    assert.deepStrictEqual(log, [['a', 3, 'delete']]);
    log.length = 0;
    cache.set('c', 4).set('d', 5);
    assert.deepStrictEqual(log, [['b', 2, 'evict']]);
    log.length = 0;
    cache.clear();
    const order = name === 'LRUCache' ? [['d', 5], ['c', 4]] :
      [['c', 4], ['d', 5]];
    assert.deepStrictEqual(log, order.map(([k, v]) => [k, v, 'clear']));
  }

  {
    // onEvict is called after the cache is updated, so it may use the cache.
    const seen = [];
    const cache = new Cache({
      capacity: 2,
      onEvict: common.mustCall(function(value, key, reason) {
        assert.strictEqual(this, undefined);
        seen.push([key, reason, cache.size, cache.has(key), [...cache.keys()]]);
        if (key === 'a') cache.set('again', 0);
      }, 2),
    });
    cache.set('a', 1).set('b', 2).set('c', 3);
    // Evicting 'a' to add 'c' calls onEvict once 'c' is in the cache, and
    // adding 'again' from onEvict evicts another entry.
    assert.strictEqual(seen.length, 2);
    assert.deepStrictEqual(seen[0].slice(0, 4), ['a', 'evict', 2, false]);
    assert.ok(seen[0][4].includes('c'));
    assert.strictEqual(seen[1][1], 'evict');
    assert.strictEqual(cache.size, 2);
    assert.ok(cache.has('again'));

    // An exception from onEvict leaves the cache in a consistent state.
    const throwing = new Cache({
      capacity: 1,
      onEvict() { throw new Error('boom'); },
    });
    throwing.set('a', 1);
    assert.throws(() => throwing.set('b', 2), /boom/);
    assert.deepStrictEqual([...throwing], [['b', 2]]);
    assert.throws(() => throwing.delete('b'), /boom/);
    assert.strictEqual(throwing.size, 0);
  }

  {
    // Iteration does not count as use.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 2, onEvict });
    cache.set('a', 1).set('b', 2);
    cache.entries().toArray();
    cache.forEach(() => {});
    cache.keys().toArray();
    cache.has('a');
    cache.peek('a');
    cache.set('c', 3);
    assert.deepStrictEqual(log, [['a', 1, 'evict']]);
  }

  {
    // keys(), values(), entries() and forEach().
    const cache = new Cache({ capacity: 4 });
    cache.set('a', 1).set('b', 2).set('c', 3);
    const keys = name === 'LRUCache' ? ['c', 'b', 'a'] : ['a', 'b', 'c'];
    const values = keys.map((k) => cache.peek(k));
    assert.deepStrictEqual([...cache.keys()], keys);
    assert.deepStrictEqual([...cache.values()], values);
    assert.deepStrictEqual([...cache.entries()],
                           keys.map((k, i) => [k, values[i]]));
    assert.strictEqual(cache[Symbol.iterator], cache.entries);
    const iterator = cache.keys();
    assert.strictEqual(Object.prototype.toString.call(iterator),
                       '[object Cache Iterator]');
    assert.strictEqual(iterator[Symbol.iterator](), iterator);
    assert.deepStrictEqual(cache.values().map((x) => x * 10).toArray(),
                           values.map((x) => x * 10));
    const calls = [];
    const thisArg = {};
    cache.forEach(function(value, key, target) {
      assert.strictEqual(this, thisArg);
      assert.strictEqual(target, cache);
      calls.push([key, value]);
    }, thisArg);
    assert.deepStrictEqual(calls, keys.map((k, i) => [k, values[i]]));
    // A done iterator stays done.
    const done = cache.keys();
    done.toArray();
    cache.set('d', 4);
    assert.deepStrictEqual(done.next(), { value: undefined, done: true });
  }

  {
    // Iterators skip entries that are deleted before they reach them, and
    // continue correctly when the current entry is deleted.
    const cache = new Cache({ capacity: 8 });
    for (let i = 0; i < 6; i++) cache.set(i, i);
    const all = [...cache.keys()];
    const iterator = cache.keys();
    assert.strictEqual(iterator.next().value, all[0]);
    cache.delete(all[0]);
    cache.delete(all[1]);
    assert.strictEqual(iterator.next().value, all[2]);
    cache.delete(all[2]);
    cache.delete(all[3]);
    // A deleted slot that is reused by a new entry is not confused with the
    // entry that the iterator saw.
    cache.set(100, 100);
    cache.set(101, 101);
    const rest = [...iterator];
    if (name === 'LRUCache') {
      // New entries are added at the front, which the iterator has passed.
      assert.deepStrictEqual(rest, all.slice(4));
    } else {
      // New entries are added at the end and are visited, as in a Map.
      assert.deepStrictEqual(rest, [...all.slice(4), 100, 101]);
    }

    // Deleting every entry during forEach().
    const visited = [];
    cache.forEach((value, key) => {
      visited.push(key);
      cache.delete(key);
    });
    assert.strictEqual(cache.size, 0);
    assert.strictEqual(visited.length, 4);

    // clear() during iteration.
    for (let i = 0; i < 4; i++) cache.set(i, i);
    const cleared = cache.keys();
    cleared.next();
    cache.clear();
    cache.set('new', 1);
    assert.deepStrictEqual([...cleared],
                           name === 'LRUCache' ? [] : ['new']);
  }

  {
    // inspect()
    const cache = new Cache({ capacity: 4 });
    assert.strictEqual(inspect(cache), `${name}(0) {}`);
    cache.set('a', 1).set('b', { c: 2 });
    const body = name === 'LRUCache' ?
      "'b' => { c: 2 }, 'a' => 1" : "'a' => 1, 'b' => { c: 2 }";
    assert.strictEqual(inspect(cache), `${name}(2) { ${body} }`);
    assert.strictEqual(inspect({ a: { b: cache } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
  }

  {
    // ttl: expired entries are removed when they are accessed.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 10, ttl: 30, onEvict });
    cache.set('a', 1);
    cache.set('b', 2, { ttl: Infinity });
    cache.set('c', 3, { ttl: 1000 * 60 });
    cache.set('d', 4);
    cache.set('e', 5);
    cache.set('f', 6);
    assert.strictEqual(cache.get('a'), 1);
    sleep(40);
    // Iteration skips expired entries without removing them.
    assert.deepStrictEqual([...cache.keys()].sort(), ['b', 'c']);
    assert.strictEqual(cache.size, 6);
    assert.strictEqual(log.length, 0);
    assert.strictEqual(cache.get('a'), undefined);
    assert.strictEqual(cache.peek('d'), undefined);
    assert.strictEqual(cache.has('e'), false);
    assert.strictEqual(cache.delete('f'), false);
    assert.deepStrictEqual(log, [
      ['a', 1, 'expire'], ['d', 4, 'expire'], ['e', 5, 'expire'],
      ['f', 6, 'expire'],
    ]);
    assert.strictEqual(cache.size, 2);
    assert.strictEqual(cache.get('b'), 2);
    assert.strictEqual(cache.get('c'), 3);

    // set() on an expired entry adds a new entry.
    log.length = 0;
    cache.set('g', 7, { ttl: 1 });
    sleep(5);
    cache.set('g', 8);
    assert.deepStrictEqual(log, [['g', 7, 'expire']]);
    assert.strictEqual(cache.get('g'), 8);

    // set() resets the ttl.
    cache.set('h', 1, { ttl: 1 });
    cache.set('h', 1, { ttl: Infinity });
    sleep(5);
    assert.strictEqual(cache.get('h'), 1);

    // prune() removes all expired entries.
    log.length = 0;
    cache.set('i', 1, { ttl: 1 });
    cache.set('j', 2, { ttl: 1 });
    sleep(5);
    assert.strictEqual(cache.prune(), 2);
    assert.deepStrictEqual(log.map((e) => e[2]), ['expire', 'expire']);
    assert.deepStrictEqual(log.map((e) => e[0]).sort(), ['i', 'j']);
    assert.strictEqual(cache.prune(), 0);
    assert.strictEqual(cache.has('i'), false);
  }

  {
    // A per-entry ttl works in a cache without a default ttl, and an
    // expired entry that is evicted is reported as expired.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 2, onEvict });
    assert.strictEqual(cache.prune(), 0);
    cache.set('a', 1, { ttl: 1 });
    cache.set('b', 2);
    sleep(5);
    cache.set('c', 3);
    assert.deepStrictEqual(log, [['a', 1, 'expire']]);
    assert.deepStrictEqual([...cache.keys()].sort(), ['b', 'c']);
  }

  {
    // Growth past the initial allocation, eviction and slot reuse.
    const cache = new Cache({ capacity: 100 });
    for (let i = 0; i < 1000; i++) cache.set(i, i * 2);
    assert.strictEqual(cache.size, 100);
    let count = 0;
    for (const [key, value] of cache) {
      assert.strictEqual(value, key * 2);
      count++;
    }
    assert.strictEqual(count, 100);
  }
}

{
  // LRUCache evicts the least recently used entry and iterates from the most
  // to the least recently used.
  const { log, onEvict } = recorder();
  const cache = new LRUCache({ capacity: 3, onEvict });
  cache.set('a', 1).set('b', 2).set('c', 3);
  cache.get('a');
  assert.deepStrictEqual([...cache.keys()], ['a', 'c', 'b']);
  cache.peek('b');
  cache.has('b');
  cache.set('d', 4);
  assert.deepStrictEqual(log, [['b', 2, 'evict']]);
  assert.deepStrictEqual([...cache.keys()], ['d', 'a', 'c']);
  cache.set('c', 30);
  assert.deepStrictEqual([...cache.keys()], ['c', 'd', 'a']);
  cache.set('e', 5);
  assert.deepStrictEqual(log.at(-1), ['a', 1, 'evict']);

  // An entry that is used during iteration moves to the front, which the
  // iterator has passed: it is not visited again (the current entry) or at
  // all (an entry that the iterator has not reached yet).
  const iterated = new LRUCache({ capacity: 10 });
  for (let i = 0; i < 6; i++) iterated.set(i, i);  // Order: 5 4 3 2 1 0
  const visited = [];
  for (const [key] of iterated) {
    visited.push(key);
    iterated.get(key);
    if (key === 4) iterated.get(1);
  }
  assert.deepStrictEqual(visited, [5, 4, 3, 2, 0]);
  // Using every entry in forEach() visits each once.
  const each = [];
  iterated.forEach((value, key) => {
    each.push(key);
    iterated.get(key);
  });
  assert.deepStrictEqual(each, [0, 2, 3, 1, 4, 5]);
  // Using the entry after the current one makes the iterator search for the
  // next entry that it has not visited.
  const skip = [];
  const iterator = iterated.keys();  // Order: 5 4 1 3 2 0
  skip.push(iterator.next().value);
  iterated.get(1);
  iterated.delete(4);
  iterated.get(5);
  skip.push(...iterator);
  assert.deepStrictEqual(skip, [5, 3, 2, 0]);
}

{
  // SieveCache follows the SIEVE algorithm. The queue is shown from the
  // newest entry to the oldest, with * for a set visited bit, and ^ for
  // the hand. A hit only sets the visited bit. An eviction starts at the
  // hand, or at the oldest entry when the hand is not set, clears the bits
  // that are set while moving towards newer entries (wrapping around to
  // the oldest), and evicts the first entry without the bit. The hand then
  // points at the entry newer than the evicted one.
  const { log, onEvict } = recorder();
  const cache = new SieveCache({ capacity: 3, onEvict });
  const evicted = () => log.map((e) => e[0]);
  cache.set('a', 1).set('b', 2).set('c', 3);  // c b a
  cache.get('a');                             // c b a*
  cache.set('d', 4);
  // The hand starts at a, clears its bit and evicts b: d c^ a
  assert.deepStrictEqual(evicted(), ['b']);
  assert.deepStrictEqual([...cache.keys()], ['a', 'c', 'd']);
  cache.set('e', 5);
  // The hand is at c, which is evicted: e d^ a
  assert.deepStrictEqual(evicted(), ['b', 'c']);
  assert.deepStrictEqual([...cache.keys()], ['a', 'd', 'e']);
  cache.get('a');
  cache.get('d');                             // e d*^ a*
  cache.set('f', 6);
  // The hand clears d and evicts e. There is no newer entry, so the hand is
  // not set: f d a*
  assert.deepStrictEqual(evicted(), ['b', 'c', 'e']);
  assert.deepStrictEqual([...cache.keys()], ['a', 'd', 'f']);
  cache.set('g', 7);
  // The hand starts at a, clears it and evicts d: g f^ a
  assert.deepStrictEqual(evicted(), ['b', 'c', 'e', 'd']);
  assert.deepStrictEqual([...cache.keys()], ['a', 'f', 'g']);
  // peek(), has() and iteration do not set the bit, set() does.
  cache.peek('f');
  cache.has('f');
  cache.entries().toArray();
  cache.set('a', 1);                          // g f^ a*
  cache.set('h', 8);
  // f is evicted: h g^ a*
  assert.deepStrictEqual(evicted(), ['b', 'c', 'e', 'd', 'f']);
  // set() on an existing key does not move it.
  assert.deepStrictEqual([...cache.keys()], ['a', 'g', 'h']);

  // When every entry is visited, the hand clears them all, wraps around and
  // evicts the entry it started from.
  const full = new SieveCache({ capacity: 3, onEvict });
  log.length = 0;
  full.set('a', 1).set('b', 2).set('c', 3);
  full.get('a');
  full.get('b');
  full.get('c');
  full.set('d', 4);
  assert.deepStrictEqual(evicted(), ['a']);
  assert.deepStrictEqual([...full.keys()], ['b', 'c', 'd']);
  // The hand is at b, and all bits are clear.
  full.set('e', 5);
  assert.deepStrictEqual(evicted(), ['a', 'b']);

  // Deleting the entry at the hand moves the hand to the next newer entry.
  const moved = new SieveCache({ capacity: 4, onEvict });
  log.length = 0;
  moved.set('a', 1).set('b', 2).set('c', 3).set('d', 4);  // d c b a
  moved.get('a');
  moved.get('c');                                         // d c* b a*
  moved.set('e', 5);              // Evicts b: e d c*^ a
  assert.deepStrictEqual(evicted(), ['b']);
  moved.delete('c');              // e d^ a
  moved.set('x', 0);              // x e d^ a
  moved.get('d');                 // x e d*^ a
  // The hand clears d and evicts e. Had the hand gone back to the oldest
  // entry, it would have evicted a: f x d a
  moved.set('f', 6);
  assert.deepStrictEqual(evicted(), ['b', 'c', 'e']);
  assert.strictEqual(log[1][2], 'delete');
  assert.deepStrictEqual([...moved.keys()], ['a', 'd', 'x', 'f']);

  // clear() resets the hand.
  moved.clear();
  log.length = 0;
  moved.set(1, 1).set(2, 2).set(3, 3).set(4, 4).set(5, 5);
  assert.deepStrictEqual(evicted(), [1]);
}

// Randomized tests against naive implementations.
class NaiveLRU {
  constructor(capacity) {
    this.capacity = capacity;
    this.map = new Map();
    this.log = [];
  }
  get(key) {
    if (!this.map.has(key)) return undefined;
    const value = this.map.get(key);
    this.map.delete(key);
    this.map.set(key, value);
    return value;
  }
  peek(key) { return this.map.get(key); }
  has(key) { return this.map.has(key); }
  set(key, value) {
    if (this.map.has(key)) {
      const old = this.map.get(key);
      this.map.delete(key);
      if (!Object.is(old, value)) this.log.push([key, old, 'set']);
    } else if (this.map.size === this.capacity) {
      const [oldest, old] = this.map.entries().next().value;
      this.map.delete(oldest);
      this.log.push([oldest, old, 'evict']);
    }
    this.map.set(key, value);
  }
  delete(key) {
    if (!this.map.has(key)) return false;
    this.log.push([key, this.map.get(key), 'delete']);
    return this.map.delete(key);
  }
  keys() { return [...this.map.keys()].reverse(); }
}

class NaiveSieve {
  constructor(capacity) {
    this.capacity = capacity;
    this.queue = [];  // Oldest first: { key, value, visited }.
    this.hand = -1;   // Index into queue, or -1 for the oldest.
    this.log = [];
  }
  find(key) { return this.queue.findIndex((e) => e.key === key); }
  get(key) {
    const i = this.find(key);
    if (i === -1) return undefined;
    this.queue[i].visited = true;
    return this.queue[i].value;
  }
  peek(key) {
    const i = this.find(key);
    return i === -1 ? undefined : this.queue[i].value;
  }
  has(key) { return this.find(key) !== -1; }
  remove(i) {
    this.queue.splice(i, 1);
    if (this.hand === i) {
      // The hand moves to the next newer entry, which is now at index i.
      if (i === this.queue.length) this.hand = -1;
    } else if (this.hand > i) {
      this.hand--;
    }
  }
  set(key, value) {
    const i = this.find(key);
    if (i !== -1) {
      const old = this.queue[i].value;
      this.queue[i].value = value;
      this.queue[i].visited = true;
      if (!Object.is(old, value)) this.log.push([key, old, 'set']);
      return;
    }
    if (this.queue.length === this.capacity) {
      let h = this.hand === -1 ? 0 : this.hand;
      while (this.queue[h].visited) {
        this.queue[h].visited = false;
        h = (h + 1) % this.queue.length;
      }
      const victim = this.queue[h];
      this.log.push([victim.key, victim.value, 'evict']);
      this.hand = h;
      this.remove(h);
    }
    this.queue.push({ key, value, visited: false });
  }
  delete(key) {
    const i = this.find(key);
    if (i === -1) return false;
    this.log.push([key, this.queue[i].value, 'delete']);
    this.remove(i);
    return true;
  }
  keys() { return this.queue.map((e) => e.key); }
}

{
  // A small deterministic PRNG.
  let seed = 12345;
  const random = () => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    return seed / 0x80000000;
  };
  for (const [Cache, Naive] of [[LRUCache, NaiveLRU], [SieveCache, NaiveSieve]]) {
    for (const capacity of [1, 3, 17, 64]) {
      const model = new Naive(capacity);
      const { log, onEvict } = recorder();
      const cache = new Cache({ capacity, onEvict });
      const keySpace = capacity * 3;
      for (let i = 0; i < 5000; i++) {
        const key = Math.floor(random() * keySpace);
        const op = random();
        if (op < 0.35) {
          assert.strictEqual(cache.get(key), model.get(key));
        } else if (op < 0.75) {
          const value = Math.floor(random() * 4);
          cache.set(key, value);
          model.set(key, value);
        } else if (op < 0.85) {
          assert.strictEqual(cache.peek(key), model.peek(key));
        } else if (op < 0.92) {
          assert.strictEqual(cache.has(key), model.has(key));
        } else if (op < 0.999) {
          assert.strictEqual(cache.delete(key), model.delete(key));
        } else {
          cache.clear();
          model.log.push(...model.keys().map((k) => [k, model.peek(k), 'clear']));
          if (Naive === NaiveLRU) model.map.clear();
          else { model.queue = []; model.hand = -1; }
        }
        assert.strictEqual(cache.size, model.keys().length);
        if (i % 50 === 0) {
          assert.deepStrictEqual([...cache.keys()], model.keys());
        }
      }
      assert.deepStrictEqual([...cache.keys()], model.keys());
      assert.deepStrictEqual(log, model.log);
    }
  }
}

{
  // Randomized iteration during mutation: every entry that is in the cache
  // for the whole iteration is visited exactly once, entries are visited in
  // the order of the cache, and no removed entry is visited after removal.
  let seed = 999;
  const random = () => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    return seed / 0x80000000;
  };
  for (const Cache of [LRUCache, SieveCache]) {
    for (let round = 0; round < 200; round++) {
      const cache = new Cache({ capacity: 16 });
      let nextKey = 0;
      for (let i = 0; i < 12; i++) cache.set(nextKey++, 0);
      const stable = new Set(cache.keys());
      const visited = [];
      for (const [key] of cache) {
        assert.ok(cache.has(key));
        assert.ok(!visited.includes(key));
        visited.push(key);
        const op = random();
        const keys = [...cache.keys()];
        const other = keys[Math.floor(random() * keys.length)];
        if (op < 0.3) {
          cache.delete(other);
          stable.delete(other);
        } else if (op < 0.5) {
          cache.set(nextKey++, 0);
          // Evictions remove some other entry.
          for (const k of stable) if (!cache.has(k)) stable.delete(k);
        } else if (op < 0.7 && Cache === SieveCache) {
          cache.get(other);
        } else if (op < 0.8) {
          cache.peek(other);
        }
      }
      for (const key of stable) {
        assert.ok(visited.includes(key), `${Cache.name} missed ${key}`);
      }
      // For SieveCache, the visit order is the insertion order.
      if (Cache === SieveCache) {
        assert.deepStrictEqual(visited, [...visited].sort((a, b) => a - b));
      }
    }
  }
}

for (const Cache of [LRUCache, SieveCache]) {
  {
    // With advanceEvery, changes to the cache advance its generation.
    const { log, onEvict } = recorder();
    const cache = new Cache({
      capacity: 10, ttl: 1, ttlUnit: 'generations', advanceEvery: 3, onEvict,
    });
    cache.set('a', 1).set('b', 2).set('c', 3);
    // The generation is complete, but the next change starts the next one, so
    // that an entry never expires during the set() that adds it.
    assert.strictEqual(cache.generation, 0);
    assert.strictEqual(cache.get('c'), 3);
    // Reads, and calls that change nothing, are not changes.
    for (let i = 0; i < 10; i++) {
      cache.get('a');
      cache.peek('a');
      cache.has('a');
      cache.delete('x');
      cache.prune();
      assert.throws(() => cache.set('a', 1, { ttl: 0 }),
                    { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.strictEqual(cache.generation, 0);
    cache.set('d', 4);
    assert.strictEqual(cache.generation, 1);
    assert.deepStrictEqual([...cache], [['d', 4]]);
    // delete() and clear() are changes when they remove something, and
    // removing an expired entry is not.
    assert.strictEqual(cache.delete('a'), false);
    assert.strictEqual(cache.delete('d'), true);
    cache.clear();
    cache.clear();
    assert.strictEqual(cache.generation, 1);
    cache.set('e', 5);
    assert.strictEqual(cache.generation, 2);
    // advance() can still be called, and starts a whole generation.
    cache.set('f', 6);
    assert.strictEqual(cache.advance(), 3);
    cache.set('g', 7).set('h', 8).set('i', 9);
    assert.strictEqual(cache.generation, 3);
    // Replacing an entry that this change expires reports it as expired.
    log.length = 0;
    cache.set('g', 10);
    assert.strictEqual(cache.generation, 4);
    assert.deepStrictEqual(log, [['g', 7, 'expire']]);

    // The shortest life: until the next change.
    const next = new Cache({
      capacity: 10, ttl: 1, ttlUnit: 'generations', advanceEvery: 1,
    });
    next.set('a', 1);
    assert.strictEqual(next.get('a'), 1);
    next.set('b', 2);
    assert.strictEqual(next.has('a'), false);
    assert.strictEqual(next.get('b'), 2);

    // A set() for which weigh() throws is not a change.
    const weighted = new Cache({
      maxWeight: 10, weigh: (v) => v, ttlUnit: 'generations', advanceEvery: 1,
    });
    weighted.set('a', 1);
    assert.throws(() => weighted.set('b', -1), { code: 'ERR_OUT_OF_RANGE' });
    assert.strictEqual(weighted.generation, 0);
    weighted.set('b', 1);
    assert.strictEqual(weighted.generation, 1);

    for (const advanceEvery of [0, -1, 1.5, NaN, Infinity]) {
      assert.throws(
        () => new Cache({ capacity: 1, ttlUnit: 'generations', advanceEvery }),
        { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.throws(
      () => new Cache({ capacity: 1, ttlUnit: 'generations', advanceEvery: '1' }),
      { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Cache({ capacity: 1, ttl: 1, advanceEvery: 1 }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }

  {
    // Options for the weight and for generations.
    const weigh = () => 1;
    const unlimited = new Cache({ maxWeight: 10, weigh });
    assert.strictEqual(unlimited.capacity, 2 ** 30);
    assert.strictEqual(unlimited.maxWeight, 10);
    assert.strictEqual(unlimited.weight, 0);
    const unweighted = new Cache({ capacity: 1 }).set('a', 1);
    assert.strictEqual(unweighted.maxWeight, undefined);
    assert.strictEqual(unweighted.weight, 0);
    assert.strictEqual(unweighted.generation, 0);
    assert.throws(() => unweighted.advance(), { code: 'ERR_INVALID_STATE' });
    for (const options of [
      { maxWeight: 1 },
      { capacity: 1, maxWeight: 1 },
      { weigh },
      { capacity: 1, weigh },
      { maxWeight: '1', weigh },
      { maxWeight: null, weigh },
      { maxWeight: 1n, weigh },
      { maxWeight: 1, weigh: 1 },
      { capacity: 1, ttl: '1', ttlUnit: 'generations' },
    ]) {
      assert.throws(() => new Cache(options), { code: 'ERR_INVALID_ARG_TYPE' });
    }
    for (const options of [
      { maxWeight: 0, weigh },
      { maxWeight: 1.5, weigh },
      { maxWeight: Infinity, weigh },
      { maxWeight: NaN, weigh },
      { maxWeight: 2 ** 53, weigh },
      { capacity: 0, maxWeight: 1, weigh },
      { capacity: 1, ttl: 1.5, ttlUnit: 'generations' },
      { capacity: 1, ttl: 0, ttlUnit: 'generations' },
    ]) {
      assert.throws(() => new Cache(options), { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.throws(() => new Cache({ capacity: 1, ttlUnit: 'seconds' }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }

  {
    // One set() can evict several entries.
    const { log, onEvict } = recorder();
    const cache = new Cache({ maxWeight: 10, weigh: (v) => v.length, onEvict });
    cache.set('a', 'aaa').set('b', 'bbb').set('c', 'ccc');
    assert.strictEqual(cache.weight, 9);
    cache.set('d', 'ddddddd');
    assert.deepStrictEqual(log, [['a', 'aaa', 'evict'], ['b', 'bbb', 'evict']]);
    assert.strictEqual(cache.weight, 10);
    assert.strictEqual(cache.size, 2);
    // Entries that weigh nothing always fit.
    log.length = 0;
    cache.set('zero', '');
    assert.deepStrictEqual(log, []);
    assert.strictEqual(cache.delete('d'), true);
    assert.strictEqual(cache.weight, 3);
    cache.clear();
    assert.strictEqual(cache.weight, 0);
    cache.set('e', 'eeeeeeeeee');
    assert.strictEqual(cache.weight, 10);
  }

  {
    // Both limits apply.
    const cache = new Cache({ capacity: 2, maxWeight: 10, weigh: (v) => v });
    cache.set('a', 1).set('b', 1).set('c', 1);
    assert.deepStrictEqual([...cache.keys()].sort(), ['b', 'c']);
    cache.set('d', 10);
    assert.deepStrictEqual([...cache], [['d', 10]]);
  }

  {
    // A value that is too heavy is not stored, and evicts nothing else.
    const { log, onEvict } = recorder();
    const cache = new Cache({ maxWeight: 10, weigh: (v) => v.length, onEvict });
    const heavy = 'x'.repeat(11);
    cache.set('a', 'aaa').set('b', 'bbb');
    assert.strictEqual(cache.set('c', heavy), cache);
    assert.deepStrictEqual(log, [['c', heavy, 'evict']]);
    assert.strictEqual(cache.has('c'), false);
    assert.strictEqual(cache.weight, 6);
    // It still replaces the value of its key, which would be out of date.
    log.length = 0;
    cache.set('a', heavy);
    assert.deepStrictEqual(log, [['a', 'aaa', 'set'], ['a', heavy, 'evict']]);
    assert.deepStrictEqual([...cache], [['b', 'bbb']]);
    assert.strictEqual(cache.weight, 3);
  }

  {
    // Replacing a value with a heavier one evicts others, not the entry.
    const { log, onEvict } = recorder();
    const cache = new Cache({ maxWeight: 10, weigh: (v) => v, onEvict });
    cache.set('a', 3).set('b', 3).set('c', 4);
    for (const key of ['a', 'b', 'c']) cache.get(key);
    cache.set('a', 10);
    assert.deepStrictEqual(
      log, [['a', 3, 'set'], ['b', 3, 'evict'], ['c', 4, 'evict']]);
    assert.deepStrictEqual([...cache], [['a', 10]]);
    assert.strictEqual(cache.weight, 10);
    cache.set('a', 1);
    assert.strictEqual(cache.weight, 1);
  }

  {
    // The weight is measured once, when the value is set.
    const { log, onEvict } = recorder();
    const weigh = common.mustCall(function(value, key) {
      assert.strictEqual(this, undefined);
      assert.strictEqual(key, 'a');
      return value.length;
    }, 3);
    const cache = new Cache({ maxWeight: 10, weigh, onEvict });
    const value = [1, 2, 3];
    cache.set('a', value);
    value.push(4, 5);
    cache.get('a');
    cache.peek('a');
    assert.strictEqual(cache.weight, 3);
    // Setting the same value measures it again.
    cache.set('a', value);
    assert.strictEqual(cache.weight, 5);
    assert.deepStrictEqual(log, []);
    // When it has become too heavy, it leaves the cache once.
    value.length = 11;
    cache.set('a', value);
    assert.deepStrictEqual(log, [['a', value, 'evict']]);
    assert.strictEqual(cache.weight, 0);
    assert.strictEqual(cache.size, 0);
  }

  {
    // When weigh() throws or returns an invalid weight, nothing changes.
    let weight = 1;
    const cache = new Cache({
      maxWeight: 10,
      weigh() {
        if (weight === 'throw') throw new Error('boom');
        return weight;
      },
      onEvict: common.mustNotCall(),
    });
    cache.set('a', 1);
    for (const [value, error] of [
      ['throw', { message: 'boom' }],
      ['1', { code: 'ERR_INVALID_ARG_TYPE' }],
      [undefined, { code: 'ERR_INVALID_ARG_TYPE' }],
      [1n, { code: 'ERR_INVALID_ARG_TYPE' }],
      [{ valueOf: () => 1 }, { code: 'ERR_INVALID_ARG_TYPE' }],
      [-1, { code: 'ERR_OUT_OF_RANGE' }],
      [NaN, { code: 'ERR_OUT_OF_RANGE' }],
      [0.5, { code: 'ERR_OUT_OF_RANGE' }],
      [Infinity, { code: 'ERR_OUT_OF_RANGE' }],
    ]) {
      weight = value;
      assert.throws(() => cache.set('a', 2), error);
      assert.throws(() => cache.set('b', 2), error);
      assert.deepStrictEqual([...cache], [['a', 1]]);
      assert.strictEqual(cache.weight, 1);
    }
  }

  {
    // The total is exact at the largest weights.
    const max = Number.MAX_SAFE_INTEGER;
    const cache = new Cache({ maxWeight: max, weigh: (v) => v });
    cache.set('a', max - 1).set('b', 1);
    assert.strictEqual(cache.weight, max);
    cache.set('c', max);
    assert.deepStrictEqual([...cache], [['c', max]]);
    cache.set('c', max - 2).set('d', 2);
    assert.strictEqual(cache.weight, max);
    cache.delete('c');
    assert.strictEqual(cache.weight, 2);
  }

  {
    // weigh() can use the cache, including to change the entry being set.
    let action;
    const cache = new Cache({
      maxWeight: 10,
      weigh(value) {
        const run = action;
        action = undefined;
        run?.();
        return value;
      },
    });
    function check() {
      const values = [...cache.values()];
      assert.strictEqual(cache.weight, values.reduce((a, b) => a + b, 0));
      assert.strictEqual(cache.size, values.length);
      assert.ok(cache.weight <= 10);
    }
    cache.set('a', 4).set('b', 4);
    action = () => cache.set('a', 5);
    cache.set('a', 6);
    assert.strictEqual(cache.peek('a'), 6);
    check();
    action = () => cache.delete('a');
    cache.set('a', 2);
    assert.strictEqual(cache.peek('a'), 2);
    check();
    action = () => cache.clear();
    cache.set('c', 3);
    assert.deepStrictEqual([...cache], [['c', 3]]);
    check();
    action = () => { for (let i = 0; i < 50; i++) cache.set(i, i % 3); };
    cache.set('c', 7);
    assert.strictEqual(cache.peek('c'), 7);
    check();
    // So can a getter of the options.
    cache.set('c', 8, { get ttl() { cache.clear(); return undefined; } });
    assert.deepStrictEqual([...cache], [['c', 8]]);
    check();
  }

  {
    // onEvict is called once the cache has been fully updated. When it
    // throws, it is not called for the other entries, as for prune().
    const calls = [];
    const cache = new Cache({
      maxWeight: 4,
      weigh: (v) => v,
      onEvict(value, key) {
        calls.push([key, [...cache], cache.weight]);
        if (key === 'b') throw new Error('boom');
      },
    });
    cache.set('a', 1).set('b', 1).set('c', 1).set('d', 1);
    assert.throws(() => cache.set('e', 4), /boom/);
    assert.deepStrictEqual(
      calls, [['a', [['e', 4]], 4], ['b', [['e', 4]], 4]]);
    assert.deepStrictEqual([...cache], [['e', 4]]);
    assert.strictEqual(cache.weight, 4);

    // It can set entries again.
    const again = new Cache({
      maxWeight: 4,
      weigh: (v) => v,
      onEvict(value, key) { if (key === 'a') again.set('z', 2); },
    });
    again.set('a', 1).set('b', 1).set('c', 4);
    assert.deepStrictEqual([...again], [['z', 2]]);
    assert.strictEqual(again.weight, 2);
  }

  {
    // A ttl in generations.
    const { log, onEvict } = recorder();
    const cache = new Cache({
      capacity: 10, ttl: 2, ttlUnit: 'generations', onEvict,
    });
    cache.set('a', 1).set('b', 2, { ttl: 1 }).set('c', 3, { ttl: Infinity });
    assert.strictEqual(cache.advance(), 1);
    assert.strictEqual(cache.generation, 1);
    // Advancing removes nothing. Iteration skips the expired entries.
    assert.strictEqual(cache.size, 3);
    assert.deepStrictEqual([...cache.keys()].sort(), ['a', 'c']);
    assert.deepStrictEqual(log, []);
    assert.strictEqual(cache.get('b'), undefined);
    assert.deepStrictEqual(log, [['b', 2, 'expire']]);
    // get() does not extend the ttl, and set() does.
    assert.strictEqual(cache.get('a'), 1);
    cache.set('d', 4).set('e', 5);
    assert.strictEqual(cache.advance(), 2);
    assert.strictEqual(cache.has('a'), false);
    cache.set('d', 4);
    assert.strictEqual(cache.advance(), 3);
    assert.strictEqual(cache.has('d'), true);
    log.length = 0;
    assert.strictEqual(cache.prune(), 1);
    assert.deepStrictEqual(log, [['e', 5, 'expire']]);
    // clear() does not reset the generation.
    cache.clear();
    assert.strictEqual(cache.generation, 3);
    cache.set('f', 6);
    assert.strictEqual(cache.advance(1), 4);
    assert.strictEqual(cache.has('f'), true);
    assert.strictEqual(cache.advance(100), 104);
    assert.strictEqual(cache.has('f'), false);
    for (const count of [0, -1, 1.5, NaN, Infinity, Number.MAX_SAFE_INTEGER]) {
      assert.throws(() => cache.advance(count), { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.throws(() => cache.advance('1'), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => cache.set('g', 1, { ttl: 0.5 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.strictEqual(cache.generation, 104);
  }
}

{
  // Replacing an entry of a SieveCache sets its visited bit, even when the
  // hand has passed it to evict others.
  const { log, onEvict } = recorder();
  const cache = new SieveCache({ maxWeight: 4, weigh: (v) => v, onEvict });
  cache.set('a', 1).set('b', 1).set('c', 1).set('d', 1);
  cache.set('a', 2);  // Evicts b: d c^ a*
  cache.set('e', 2);  // Evicts c and d: e a*
  cache.set('f', 2);  // Clears a, evicts e: f a
  assert.deepStrictEqual(
    log.filter((e) => e[2] === 'evict').map((e) => e[0]), ['b', 'c', 'd', 'e']);
  assert.deepStrictEqual([...cache], [['a', 2], ['f', 2]]);
}

for (const Cache of [LRUCache, SieveCache]) {
  // The values are also held here, so that they are not collected.
  const values = Object.fromEntries(
    ['a', 'b', 'c', 'd', 'e'].map((name) => [name, { name }]));
  const { a, b, c, d, e } = values;

  {
    // get() revives an evicted entry whose value is still alive.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 2, weakCapacity: 10, onEvict });
    assert.strictEqual(cache.weakCapacity, 10);
    cache.set('a', a).set('b', b).set('c', c);
    assert.deepStrictEqual(log, [['a', a, 'evict']]);
    // An evicted entry is not counted or iterated.
    assert.strictEqual(cache.size, 2);
    assert.deepStrictEqual([...cache.keys()].sort(), ['b', 'c']);
    // has() and peek() find it without reviving it.
    assert.strictEqual(cache.has('a'), true);
    assert.strictEqual(cache.peek('a'), a);
    assert.strictEqual(cache.size, 2);
    assert.deepStrictEqual([...cache.keys()].sort(), ['b', 'c']);
    // Reviving it evicts another entry, which can be revived in turn.
    log.length = 0;
    assert.strictEqual(cache.get('a'), a);
    assert.deepStrictEqual(log, [['b', b, 'evict']]);
    assert.deepStrictEqual([...cache.keys()].sort(), ['a', 'c']);
    assert.strictEqual(cache.get('b'), b);
    assert.strictEqual(cache.size, 2);
    assert.strictEqual(cache.get('x'), undefined);
  }

  {
    // set(), delete() and clear() also apply to evicted entries, so that an
    // old value never comes back.
    const { log, onEvict } = recorder();
    const cache = new Cache({ capacity: 1, weakCapacity: 10, onEvict });
    cache.set('a', a).set('b', b);
    log.length = 0;
    cache.set('a', c);
    assert.deepStrictEqual(log, [['b', b, 'evict']]);
    assert.strictEqual(cache.delete('a'), true);
    assert.strictEqual(cache.get('a'), undefined);
    log.length = 0;
    // onEvict has already been called for an entry that was evicted.
    assert.strictEqual(cache.delete('b'), true);
    assert.strictEqual(cache.delete('b'), false);
    assert.strictEqual(cache.get('b'), undefined);
    assert.deepStrictEqual(log, []);
    cache.set('a', a).set('b', b);
    cache.clear();
    assert.strictEqual(cache.has('a'), false);
    cache.set('a', a).set('b', b);
    cache.delete('b');
    assert.strictEqual(cache.size, 0);
    cache.clear();
    assert.strictEqual(cache.has('a'), false);
    // Only evictions keep an entry.
    cache.set('a', a);
    cache.delete('a');
    assert.strictEqual(cache.has('a'), false);
    cache.set('a', a);
    cache.set('a', b);
    cache.set('c', c);
    assert.strictEqual(cache.get('a'), b);
  }

  {
    // The entry that was evicted first is dropped when there are too many.
    const cache = new Cache({ capacity: 1, weakCapacity: 2 });
    cache.set('a', a).set('b', b).set('c', c).set('d', d);
    assert.deepStrictEqual(Object.keys(values).filter((k) => cache.has(k)),
                           ['b', 'c', 'd']);
    // Reviving b evicts d.
    assert.strictEqual(cache.get('b'), b);
    cache.set('e', e);
    assert.deepStrictEqual(Object.keys(values).filter((k) => cache.has(k)),
                           ['b', 'd', 'e']);
    // -0 is normalized.
    cache.set(-0, a).set('a', a);
    assert.strictEqual(cache.get(-0), a);
    assert.ok(Object.is([...cache.keys()][0], 0));
  }

  {
    // Without a weakCapacity, and for primitive values, entries are gone.
    const plain = new Cache({ capacity: 1 }).set('a', a).set('b', b);
    assert.strictEqual(plain.weakCapacity, 0);
    assert.strictEqual(plain.get('a'), undefined);
    const cache = new Cache({ capacity: 1, weakCapacity: 100 });
    for (const value of [1, 'a', null, undefined, true, 1n, Symbol('a')]) {
      cache.set('a', value).set('b', b);
      assert.strictEqual(cache.has('a'), false);
    }
    const fn = () => {};
    cache.set('a', fn).set('b', b);
    assert.strictEqual(cache.get('a'), fn);
    assert.throws(() => new Cache({ capacity: 1, weakCapacity: '1' }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    for (const weakCapacity of [-1, 1.5, Infinity, 2 ** 30 + 1]) {
      assert.throws(() => new Cache({ capacity: 1, weakCapacity }),
                    { code: 'ERR_OUT_OF_RANGE' });
    }
    new Cache({ capacity: 1, weakCapacity: 0 });
  }

  {
    // A revived entry keeps its expiry and its weight.
    const weigh = common.mustCall((value) => value.weight, 5);
    const cache = new Cache({
      maxWeight: 10, weigh, weakCapacity: 10, ttlUnit: 'generations',
    });
    const heavy = { weight: 6 };
    const other = { weight: 6 };
    const light = { weight: 1 };
    cache.set('heavy', heavy, { ttl: 2 });
    cache.set('light', light);
    cache.set('other', other);
    assert.strictEqual(cache.has('heavy'), true);
    assert.strictEqual(cache.weight <= 10, true);
    heavy.weight = 100;
    cache.advance();
    assert.strictEqual(cache.get('heavy'), heavy);
    assert.strictEqual(cache.has('other'), true);
    const strong = [...cache.keys()];
    assert.ok(strong.includes('heavy') && !strong.includes('other'));
    assert.strictEqual(cache.weight, strong.includes('light') ? 7 : 6);
    assert.strictEqual(cache.get('other'), other);
    cache.advance();
    assert.strictEqual(cache.has('heavy'), false);
    assert.strictEqual(cache.get('heavy'), undefined);
    // A value that is too heavy is not kept, and replaces an evicted one.
    heavy.weight = 6;
    cache.set('heavy', heavy);
    assert.strictEqual(cache.has('other'), true);
    cache.set('other', { weight: 11 });
    assert.strictEqual(cache.has('other'), false);
  }

  {
    // onEvict is called once get() has revived the entry, and can throw.
    let fail = false;
    const cache = new Cache({
      capacity: 1,
      weakCapacity: 10,
      onEvict: common.mustCall(() => {
        if (!fail) return;
        assert.deepStrictEqual([...cache], [['a', a]]);
        throw new Error('boom');
      }, 3),
    });
    cache.set('a', a).set('b', b);
    fail = true;
    assert.throws(() => cache.get('a'), { message: 'boom' });
    assert.deepStrictEqual([...cache], [['a', a]]);
    fail = false;
    assert.strictEqual(cache.get('b'), b);
  }
}

// Values that have been collected can't be revived.
async function testCollected() {
  setFlagsFromString('--expose-gc');
  const gc = runInNewContext('gc');
  // A WeakRef keeps its value alive until the job in which it was created or
  // read ends.
  async function collect() {
    for (let i = 0; i < 3; i++) {
      await setImmediate();
      gc();
    }
  }
  for (const Cache of [LRUCache, SieveCache]) {
    const cache = new Cache({ capacity: 1, weakCapacity: 10 });
    const kept = { kept: true };
    cache.set('kept', kept);
    cache.set('get', {}).set('has', {}).set('peek', {}).set('delete', {});
    cache.set('strong', {});
    await collect();
    assert.strictEqual(cache.get('get'), undefined);
    assert.strictEqual(cache.has('has'), false);
    assert.strictEqual(cache.peek('peek'), undefined);
    assert.strictEqual(cache.delete('delete'), false);
    // The cache itself still holds its entries.
    assert.deepStrictEqual([...cache], [['strong', {}]]);
    assert.strictEqual(cache.get('kept'), kept);

    // prune() drops the keys of collected values, and counts only the expired
    // entries of the cache.
    const key = {};
    const ref = new WeakRef(key);
    const pruned = new Cache({ capacity: 1, weakCapacity: 10 });
    (() => { pruned.set({ large: 'key' }, {}); })();
    const keyRef = new WeakRef([...pruned.keys()][0]);
    pruned.set(key, kept).set('a', 1);
    await collect();
    assert.notStrictEqual(keyRef.deref(), undefined);
    assert.strictEqual(pruned.prune(), 0);
    await collect();
    assert.strictEqual(keyRef.deref(), undefined);
    assert.strictEqual(ref.deref(), key);
    assert.strictEqual(pruned.get(key), kept);
  }
}

testCollected().then(common.mustCall());

// A naive cache with a weight and a ttl in generations.
class NaiveWeighted {
  constructor(sieve, capacity, maxWeight, advanceEvery, weakCapacity = 0) {
    this.weakCapacity = weakCapacity;
    this.evicted = [];  // Evicted first at the front.
    this.advanceEvery = advanceEvery;
    this.changes = 0;
    this.sieve = sieve;
    this.capacity = capacity;
    this.maxWeight = maxWeight;
    this.queue = [];  // Oldest (or least recently used) first.
    this.hand = undefined;  // The entry at the hand.
    this.generation = 0;
    this.log = [];
  }
  get weight() { return this.queue.reduce((sum, e) => sum + e.weight, 0); }
  expired(entry) { return entry.expires <= this.generation; }
  advance() {
    this.changes = 0;
    return ++this.generation;
  }
  change() {
    if (this.changes === this.advanceEvery) this.advance();
    this.changes++;
  }
  remove(entry, reason) {
    const i = this.queue.indexOf(entry);
    this.queue.splice(i, 1);
    if (this.hand === entry) this.hand = this.queue[i];
    if (reason !== undefined) this.log.push([entry.key, entry.value, reason]);
  }
  // Finds an entry, removing it when it has expired.
  find(key) {
    const entry = this.queue.find((e) => e.key === key);
    if (entry === undefined || !this.expired(entry)) return entry;
    this.remove(entry, 'expire');
  }
  use(entry) {
    if (this.sieve) {
      entry.visited = true;
    } else {
      this.queue.splice(this.queue.indexOf(entry), 1);
      this.queue.push(entry);
    }
  }
  findEvicted(key) {
    return this.evicted.find((e) => e.key === key && !this.expired(e));
  }
  forget(key) {
    this.evicted = this.evicted.filter((e) => e.key !== key);
  }
  peek(key) { return (this.find(key) ?? this.findEvicted(key))?.value; }
  get(key) {
    let entry = this.find(key);
    if (entry !== undefined) {
      this.use(entry);
    } else if ((entry = this.findEvicted(key)) !== undefined) {
      this.forget(key);
      this.add(entry);
    }
    return entry?.value;
  }
  add(entry) {
    while (this.queue.length === this.capacity ||
           this.weight + entry.weight > this.maxWeight) this.evict();
    entry.visited = false;
    this.queue.push(entry);
  }
  evict(keep) {
    let victim = this.queue[0];
    if (this.sieve) {
      victim = this.hand ?? victim;
      while (victim.visited || victim === keep) {
        victim.visited = false;
        victim = this.queue[this.queue.indexOf(victim) + 1] ?? this.queue[0];
      }
      this.hand = victim;
    }
    const expired = this.expired(victim);
    this.remove(victim, expired ? 'expire' : 'evict');
    if (!expired && this.weakCapacity > 0 && typeof victim.value === 'object') {
      if (this.evicted.length === this.weakCapacity) this.evicted.shift();
      this.evicted.push(victim);
    }
  }
  set(key, value, weight, ttl) {
    this.change();
    const expires = this.generation + ttl;
    const entry = this.find(key);
    if (entry !== undefined && entry.value !== value) {
      this.log.push([key, entry.value, 'set']);
    }
    this.forget(key);
    if (weight > this.maxWeight) {
      if (entry !== undefined) this.remove(entry);
      this.log.push([key, value, 'evict']);
      return;
    }
    if (entry === undefined) {
      this.add({ key, value, weight, expires });
      return;
    }
    Object.assign(entry, { value, weight, expires });
    this.use(entry);
    while (this.weight > this.maxWeight) this.evict(entry);
    if (this.sieve) entry.visited = true;
  }
  delete(key) {
    const entry = this.find(key);
    if (entry === undefined) {
      const found = this.findEvicted(key) !== undefined;
      this.forget(key);
      return found;
    }
    this.remove(entry, 'delete');
    this.change();
    return true;
  }
  prune() {
    const expired = this.queue.filter((e) => this.expired(e));
    if (!this.sieve) expired.reverse();
    for (const entry of expired) this.remove(entry, 'expire');
    this.evicted = this.evicted.filter((e) => !this.expired(e));
    return expired.length;
  }
  keys() {
    const keys = this.queue.filter((e) => !this.expired(e)).map((e) => e.key);
    return this.sieve ? keys : keys.reverse();
  }
}

{
  let seed = 4321;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    return Math.floor(seed / 0x80000000 * n);
  };
  for (const Cache of [LRUCache, SieveCache]) {
    // Held here, so that they are not collected.
    const objects = [{}, {}, {}];
    for (const [capacity, maxWeight, advanceEvery, weakCapacity] of [
      [undefined, 1], [undefined, 20], [undefined, 200], [5, 20], [30, 100],
      [undefined, 200, 1], [30, 100, 7],
      [undefined, 20, undefined, 1], [5, 20, undefined, 4], [10, 50, 5, 100],
    ]) {
      const model = new NaiveWeighted(Cache === SieveCache, capacity, maxWeight,
                                      advanceEvery, weakCapacity);
      const { log, onEvict } = recorder();
      let weight;
      const cache = new Cache({
        capacity,
        maxWeight,
        weigh: () => weight,
        ttlUnit: 'generations',
        advanceEvery,
        weakCapacity,
        onEvict,
      });
      for (let i = 0; i < 5000; i++) {
        const key = random(40);
        const op = random(100);
        if (op < 30) {
          assert.strictEqual(cache.get(key), model.get(key));
        } else if (op < 80) {
          const value = objects[random(4)] ?? 1;
          const ttl = random(3) === 0 ? 1 + random(5) : Infinity;
          weight = random(10) === 0 ? random(maxWeight * 1.5) : random(10);
          cache.set(key, value, { ttl });
          model.set(key, value, weight, ttl);
        } else if (op < 88) {
          assert.strictEqual(cache.delete(key), model.delete(key));
        } else if (op < 93) {
          assert.strictEqual(cache.peek(key), model.peek(key));
        } else if (op < 94) {
          assert.strictEqual(cache.has(key), model.peek(key) !== undefined);
        } else if (op < 98) {
          assert.strictEqual(cache.advance(), model.advance());
        } else {
          assert.strictEqual(cache.prune(), model.prune());
        }
        assert.strictEqual(cache.size, model.queue.length);
        assert.strictEqual(cache.weight, model.weight);
        assert.strictEqual(cache.generation, model.generation);
        assert.ok(cache.weight <= maxWeight);
        assert.deepStrictEqual([...cache.keys()], model.keys());
      }
      assert.deepStrictEqual(log, model.log);
    }
  }
}

{
  // inspect() shows up to maxArrayLength entries.
  for (const Class of [LRUCache, SieveCache]) {
    const cache = new Class({ capacity: 200 });
    for (let i = 0; i < 200; i++) cache.set(i, i);
    const first = Class === LRUCache ? 199 : 0;
    assert.strictEqual(
      inspect(cache, { maxArrayLength: 1 }),
      `${Class.name}(200) { ${first} => ${first}, ... 199 more items }`);
    assert.match(inspect(cache), /, \.\.\. 100 more items }$/);
    assert.match(inspect(cache, { maxArrayLength: 199 }), /, \.\.\. 1 more item }$/);
    assert.strictEqual(inspect(cache, { maxArrayLength: 0 }),
                       `${Class.name}(200) { ... 200 more items }`);
    assert.doesNotMatch(inspect(cache, { maxArrayLength: null }), /more item/);
  }
}
