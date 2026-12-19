# Collections

<!--introduced_in=REPLACEME-->

The `node:collections/*` modules provide collection data structures that
applications commonly implement for themselves. Each structure has its own
module, and each module is documented in its own section with its own
stability index. Enable the modules with [`--experimental-collections`][].

The modules are only available under the `node:` scheme. Loading a module
emits an `ExperimentalWarning`.

The implementation is shared with the [`@nodejs/collections`][] package,
which provides the same modules to versions of Node.js without them.

| Module                        | Data structures                         |
| ----------------------------- | --------------------------------------- |
| `node:collections/ringbuffer` | Double-ended queues and bounded windows |
| `node:collections/cache`      | LRU and SIEVE caches                    |

The modules follow these conventions:

* Keys and values are compared with the [SameValueZero][] algorithm, as in
  {Map} and {Set}, unless a section says otherwise.
* Structures that can be iterated have `keys()`, `values()`, `entries()`,
  `forEach()` and `[Symbol.iterator]()` methods, and iterate as {Map} does.
  An iterator is live: items added before it reaches the end are visited,
  and items removed before it reaches them are not. Once an iterator has
  returned `done: true`, it stays done. Iterators inherit from
  `Iterator.prototype`, so the iterator helpers such as `map()` and
  `toArray()` are available.
* The size of a structure is its `size` property.
* Classes with a `Float64` prefix only accept numbers, and store them
  unboxed, so the garbage collector does not need to visit the items they
  hold.
* Structures that are much faster when they cannot change are built from a
  mutable structure with a `freeze()` method, or with a static `from()`
  method, and return a separate frozen class.

## Ring buffers

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/collections/ringbuffer.js -->

The `node:collections/ringbuffer` module provides double-ended queues stored in
a circular buffer. Adding or removing an item at either end, and reading or
writing an item by index, take constant time. Use a ring buffer instead of an
array that is used as a queue, where `array.shift()` takes time proportional
to the length of the array.

```mjs
import { RingBuffer } from 'node:collections/ringbuffer';

const queue = new RingBuffer();
queue.push('a');
queue.push('b');
console.log(queue.shift()); // 'a'
```

```cjs
const { RingBuffer } = require('node:collections/ringbuffer');

const queue = new RingBuffer();
queue.push('a');
queue.push('b');
console.log(queue.shift()); // 'a'
```

A ring buffer with a `capacity` holds at most that many items. By default,
adding an item to a full buffer removes the item at the other end, which keeps
a window of the most recent items:

```mjs
import { Float64RingBuffer } from 'node:collections/ringbuffer';

const latencies = new Float64RingBuffer({ capacity: 3 });
for (const ms of [12, 15, 11, 30]) latencies.push(ms);
console.log(latencies.toArray()); // [ 15, 11, 30 ]
```

```cjs
const { Float64RingBuffer } = require('node:collections/ringbuffer');

const latencies = new Float64RingBuffer({ capacity: 3 });
for (const ms of [12, 15, 11, 30]) latencies.push(ms);
console.log(latencies.toArray()); // [ 15, 11, 30 ]
```

When items are only ever added at the back, a [`SlidingWindow`][] keeps such a
window with less work per item.

### Class: `RingBuffer`

<!-- YAML
added: REPLACEME
-->

A double-ended queue that can hold any value.

#### `new RingBuffer([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `capacity` {number} The maximum number of items, an integer from `1` to
    `2 ** 30`. **Default:** `Infinity`, which means that the buffer grows as
    needed.
  * `overflow` {string} What happens when an item is added to a buffer that
    holds `capacity` items. With `'overwrite'`, the item at the other end is
    removed. With `'throw'`, an [`ERR_INVALID_STATE`][] error is thrown.
    **Default:** `'overwrite'`.

#### Static method: `RingBuffer.from(iterable[, options])`

<!-- YAML
added: REPLACEME
-->

* `iterable` {Iterable}
* `options` {Object} As for [`new RingBuffer()`][].
* Returns: {RingBuffer}

Creates a ring buffer and pushes each item of `iterable` into it.

#### `ringBuffer.at(index)`

<!-- YAML
added: REPLACEME
-->

* `index` {number} A negative index counts back from the back of the buffer.
* Returns: {any} The item, or `undefined` when `index` is out of range.

The index is converted as by [`Array.prototype.at()`][].

#### `ringBuffer.capacity`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The maximum number of items, or `Infinity`.

#### `ringBuffer.clear()`

<!-- YAML
added: REPLACEME
-->

Removes all items.

#### `ringBuffer.entries()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} `[index, item]` pairs, from front to back.

#### `ringBuffer.forEach(callback[, thisArg])`

<!-- YAML
added: REPLACEME
-->

* `callback` {Function}
  * `item` {any}
  * `index` {number}
  * `ringBuffer` {RingBuffer}
* `thisArg` {any}

Calls `callback` for each item, from front to back.

#### `ringBuffer.includes(value)`

<!-- YAML
added: REPLACEME
-->

* `value` {any}
* Returns: {boolean}

#### `ringBuffer.keys()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The indices of the items.

#### `ringBuffer.pop()`

<!-- YAML
added: REPLACEME
-->

* Returns: {any} The item at the back, or `undefined` when the buffer is
  empty.

Removes the item at the back and returns it.

#### `ringBuffer.push(value)`

<!-- YAML
added: REPLACEME
-->

* `value` {any}
* Returns: {number} The new size.

Adds `value` at the back.

#### `ringBuffer.set(index, value)`

<!-- YAML
added: REPLACEME
-->

* `index` {number} A negative index counts back from the back of the buffer.
* `value` {any}

Replaces the item at `index`. Throws [`ERR_OUT_OF_RANGE`][] when `index` is
out of range.

#### `ringBuffer.shift()`

<!-- YAML
added: REPLACEME
-->

* Returns: {any} The item at the front, or `undefined` when the buffer is
  empty.

Removes the item at the front and returns it.

#### `ringBuffer.size`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The number of items.

#### `ringBuffer.toArray()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Array} The items, from front to back.

#### `ringBuffer.trimBack(count)`

<!-- YAML
added: REPLACEME
-->

* `count` {integer}
* Returns: {integer} The number of items removed.

Removes up to `count` items from the back.

#### `ringBuffer.trimFront(count)`

<!-- YAML
added: REPLACEME
-->

* `count` {integer}
* Returns: {integer} The number of items removed.

Removes up to `count` items from the front. This is faster than calling
`shift()` `count` times.

#### `ringBuffer.unshift(value)`

<!-- YAML
added: REPLACEME
-->

* `value` {any}
* Returns: {number} The new size.

Adds `value` at the front.

#### `ringBuffer.values()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The items, from front to back.

`ringBuffer[Symbol.iterator]()` is the same function.

### Class: `Float64RingBuffer`

<!-- YAML
added: REPLACEME
-->

A ring buffer of numbers, stored in a {Float64Array}. It has the same methods
and options as [`RingBuffer`][], but `push()`, `unshift()` and `set()` throw
[`ERR_INVALID_ARG_TYPE`][] for a value that is not a number, and it has a
`toFloat64Array()` method.

#### `float64RingBuffer.toFloat64Array()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Float64Array} A copy of the items, from front to back.

### Class: `SlidingWindow`

<!-- YAML
added: REPLACEME
-->

The most recent items pushed, up to a fixed capacity. Pushing an item into a
full window removes the oldest item. Items can only be added at the back, and
are only removed when they are pushed out or the window is cleared, so
`push()` does less work than on a [`RingBuffer`][] with a `capacity`. Use a
`SlidingWindow` to keep the last _n_ samples, events or log lines.

```mjs
import { SlidingWindow } from 'node:collections/ringbuffer';

const recent = new SlidingWindow({ capacity: 3 });
for (const line of ['a', 'b', 'c', 'd']) recent.push(line);
console.log(recent.toArray()); // [ 'b', 'c', 'd' ]
console.log(recent.at(-1)); // 'd'
```

```cjs
const { SlidingWindow } = require('node:collections/ringbuffer');

const recent = new SlidingWindow({ capacity: 3 });
for (const line of ['a', 'b', 'c', 'd']) recent.push(line);
console.log(recent.toArray()); // [ 'b', 'c', 'd' ]
console.log(recent.at(-1)); // 'd'
```

Index `0` is the oldest item. Iterators and `forEach()` are live, as for
{Map}: an item that is pushed out before an iterator reaches it is not
visited.

#### `new SlidingWindow(options)`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `capacity` {number} The maximum number of items, an integer from `1` to
    `2 ** 30`. Required.

The storage grows as items are added, up to `capacity` slots.

#### Static method: `SlidingWindow.from(iterable, options)`

<!-- YAML
added: REPLACEME
-->

* `iterable` {Iterable}
* `options` {Object} As for [`new SlidingWindow()`][].
* Returns: {SlidingWindow}

Creates a window and pushes each item of `iterable` into it, so that it holds
the last `capacity` items.

#### `slidingWindow.at(index)`

<!-- YAML
added: REPLACEME
-->

* `index` {number} A negative index counts back from the newest item.
* Returns: {any} The item, or `undefined` when `index` is out of range.

The index is converted as by [`Array.prototype.at()`][].

#### `slidingWindow.capacity`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The maximum number of items.

#### `slidingWindow.clear()`

<!-- YAML
added: REPLACEME
-->

Removes all items.

#### `slidingWindow.entries()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} `[index, item]` pairs, from oldest to newest.

#### `slidingWindow.forEach(callback[, thisArg])`

<!-- YAML
added: REPLACEME
-->

* `callback` {Function}
  * `item` {any}
  * `index` {number}
  * `slidingWindow` {SlidingWindow}
* `thisArg` {any}

Calls `callback` for each item, from oldest to newest.

#### `slidingWindow.includes(value)`

<!-- YAML
added: REPLACEME
-->

* `value` {any}
* Returns: {boolean}

#### `slidingWindow.keys()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The indices of the items.

#### `slidingWindow.push(value)`

<!-- YAML
added: REPLACEME
-->

* `value` {any}
* Returns: {number} The new size.

Adds `value` as the newest item. When the window is full, the oldest item is
removed.

#### `slidingWindow.size`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The number of items.

#### `slidingWindow.toArray()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Array} The items, from oldest to newest.

#### `slidingWindow.values()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The items, from oldest to newest.

`slidingWindow[Symbol.iterator]()` is the same function.

## Caches

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/collections/cache.js -->

The `node:collections/cache` module provides maps that hold at most a fixed
number of entries, or entries up to a fixed total weight. When a cache is full,
adding an entry first removes (evicts) others. [`LRUCache`][] evicts the least
recently used entry. [`SieveCache`][] uses the [SIEVE][] algorithm, which often
keeps more of the entries that are used again, and makes a hit cheaper because
it does not reorder anything. Both classes have the same methods and options.

```mjs
import { LRUCache } from 'node:collections/cache';

const cache = new LRUCache({ capacity: 2 });
cache.set('a', 1).set('b', 2);
cache.get('a');
cache.set('c', 3); // Evicts 'b', the least recently used entry.
console.log(cache.has('b')); // false
console.log([...cache.keys()]); // [ 'c', 'a' ]
```

```cjs
const { LRUCache } = require('node:collections/cache');

const cache = new LRUCache({ capacity: 2 });
cache.set('a', 1).set('b', 2);
cache.get('a');
cache.set('c', 3); // Evicts 'b', the least recently used entry.
console.log(cache.has('b')); // false
console.log([...cache.keys()]); // [ 'c', 'a' ]
```

Entries can expire after a time to live (`ttl`), given in milliseconds for
the whole cache or for each entry. Expiry is measured with a monotonic clock
and checked lazily: an expired entry stays in the cache, and counts towards
`size` and `capacity`, until `get()`, `peek()`, `has()`, `set()` or
`delete()` is called with its key, it is evicted, or `prune()` is called.
Iteration skips expired entries but does not remove them. A cache in which no
entry has a `ttl` does not read the clock.

```mjs
import { SieveCache } from 'node:collections/cache';

const sessions = new SieveCache({
  capacity: 10_000,
  ttl: 60_000,
  onEvict(session, id, reason) {
    console.log(`session ${id} removed: ${reason}`);
  },
});
sessions.set('id1', { user: 'alice' });
sessions.set('id2', { user: 'bob' }, { ttl: 5_000 });
```

```cjs
const { SieveCache } = require('node:collections/cache');

const sessions = new SieveCache({
  capacity: 10_000,
  ttl: 60_000,
  onEvict(session, id, reason) {
    console.log(`session ${id} removed: ${reason}`);
  },
});
sessions.set('id1', { user: 'alice' });
sessions.set('id2', { user: 'bob' }, { ttl: 5_000 });
```

With `ttlUnit: 'generations'`, a `ttl` is a number of generations instead of
milliseconds, so entries expire without a timer or a clock. A cache starts at
generation `0`, and advances in one or both of these ways:

* With `advanceEvery`, by itself, after that number of changes to the cache.
* When `advance()` is called, at points that the application chooses, such as
  each batch, or each time that a configuration is reloaded. Without
  `advanceEvery`, entries do not expire until the application does this.

Advancing takes constant time and removes nothing: expired entries are found in
the same way as with milliseconds.

```js
const cache = new LRUCache({
  capacity: 1000,
  ttl: 1,
  ttlUnit: 'generations',
  advanceEvery: 2,
});
cache.set('a', 1).set('b', 2);
console.log(cache.has('a')); // true
cache.set('c', 3); // The third change starts generation 1.
console.log(cache.has('a')); // false
```

The changes that are counted are the calls to `set()`, the calls to `delete()`
that remove an entry that has not expired or been evicted, and the calls to
`clear()` when the cache is not empty.
Reading, `prune()`, evictions, and calls to `set()` that throw before they change
the cache are not counted, so the entries of a cache that is only read do not
expire. The change after the
last one of a generation starts the next generation before it takes effect, so
an entry never expires during the call to `set()` that adds it. An entry expires
between `(ttl - 1) * advanceEvery + 1` and `ttl * advanceEvery` changes after it
was set, or earlier if `advance()` is called. A call to `advance()` starts
counting again.

With `advance()`:

```js
const cache = new LRUCache({
  capacity: 1000,
  ttl: 2,
  ttlUnit: 'generations',
});
cache.set('a', 1);
cache.advance();
console.log(cache.has('a')); // true
cache.advance();
console.log(cache.has('a')); // false
```

A cache can also limit the total weight of its entries, such as their size in
bytes, with `maxWeight` and a `weigh` function. When both `capacity` and
`maxWeight` are given, both limits apply.

```js
const cache = new LRUCache({
  maxWeight: 64,
  weigh: (value) => value.byteLength,
});
cache.set('a', new Uint8Array(32)).set('b', new Uint8Array(32));
cache.set('c', new Uint8Array(48)); // Evicts 'a' and 'b'.
console.log(cache.size, cache.weight); // 1 48
cache.set('d', new Uint8Array(65)); // Is not stored, and evicts nothing else.
console.log(cache.has('c'), cache.has('d')); // true false
```

* `weigh(value, key)` is called once for each call to `set()`, before the cache
  is read or changed. When it throws, or returns anything other than an integer
  from `0` to `Number.MAX_SAFE_INTEGER`, `set()` throws and the cache is not
  changed. It can use the cache: what it does is complete before the entry is
  set.
* The weight is not measured again when a value changes while it is in the
  cache. Call `set()` again with the same value to update its weight.
* The cache relies on the weight that `weigh()` returns. A property such as
  `byteLength` can be overridden by whoever creates the value, so check values
  that are not trusted before weighing them.
* An entry with a weight of `0` always fits, so without a `capacity`, the number
  of such entries is only limited to `2 ** 30`.
* A value that weighs more than `maxWeight` is not stored, and no other entries
  are evicted for it. `onEvict` is called for the value with the reason
  `'evict'`. If there was an entry for its key, that entry is removed, as its
  value has been replaced.

With a `weakCapacity`, a cache remembers up to that number of evicted entries,
with a {WeakRef} to each value. `get()` revives such an entry when its value has
not been garbage collected, for example because the application still uses it:
the entry is added to the cache again, which can evict others. This avoids
loading or creating a second copy of a value that is still in memory.

```js
const cache = new LRUCache({ capacity: 1, weakCapacity: 100 });
const user = { name: 'alice' };
cache.set('id1', user);
cache.set('id2', { name: 'bob' }); // Evicts 'id1'.
console.log(cache.size); // 1
console.log(cache.get('id1') === user); // true
```

* Only entries that are evicted to make room are remembered, and only when the
  value is an object or a function. Entries that expired, and values that weigh
  more than `maxWeight`, are not.
* `has()` and `peek()` find these entries without reviving them. `size`, `weight`
  and iteration do not include them. `set()`, `delete()` and `clear()` remove
  them, so an old value never comes back.
* A revived entry keeps its expiry and its weight: `weigh` is not called again.
* When there are more than `weakCapacity`, the entry that was evicted first is
  forgotten. The keys are held strongly until then, or until `prune()` is called
  or the key is looked up once the value has been collected.
* `onEvict` is called with `'evict'` when the entry is evicted, and is not called
  when it is revived or forgotten. Do not use `onEvict` to close or reuse values
  in a cache with a `weakCapacity`, as they can be returned again.
* Whether an entry can be revived depends on when the garbage collector runs, so
  a program should not rely on it. JavaScript also keeps the target of a
  {WeakRef} alive until the current job ends, so the values that are evicted by
  a long synchronous loop are not collected until after the loop, even when
  they exceed the limits of the cache.

The `onEvict` option is called as `onEvict(value, key, reason)`, with `this`
set to `undefined`, each time a value leaves the cache. `reason` is one of:

* `'evict'`: the entry was evicted to make room for another entry, or was not
  stored because it weighs more than `maxWeight`.
* `'expire'`: the entry had expired. This is reported when an expired entry
  is found by `get()`, `peek()`, `has()`, `set()`, `delete()` or `prune()`,
  or is evicted.
* `'delete'`: the entry was removed with `delete()`.
* `'set'`: `set()` replaced the value of the entry with a different value.
  It is not called when the new value is the same as the old value, as by
  the [SameValueZero][] algorithm.
* `'clear'`: the entry was removed with `clear()`. It is called for each
  entry, in iteration order, after all entries have been removed.

`onEvict` is called after the cache has been fully updated, for example
after the new entry that caused an eviction has been added, so it can use
the cache, including to add or remove entries. When it throws, the
exception is propagated to the caller, and the cache stays consistent; when
`clear()`, `prune()` or, with a `maxWeight`, `set()` remove several entries,
`onEvict` is not called for the entries after the one for which it threw.
When `set()` removes several, `onEvict` is first called for the previous value
of the key, and then for the evicted entries in the order in which they were
evicted.

Iteration never counts as a use of an entry and never changes the cache. An
iterator is live, as for a {Map}, with these differences in order:

* An `LRUCache` iterates from the most to the least recently used entry. An
  entry that is added, or that is used with `get()` or `set()`, moves to the
  front, which the iterator has already passed, so it is not visited (again)
  by an iterator that has started. Calling `cache.get(key)` for each entry
  in a loop over the cache visits each entry once.
* A `SieveCache` iterates from the oldest to the newest entry. Entries do not
  move, so the rules are exactly those of a {Map}: entries added before the
  iterator reaches the end are visited.

In both, entries that are removed before the iterator reaches them are not
visited.

### Class: `LRUCache`

<!-- YAML
added: REPLACEME
-->

A cache that evicts the least recently used entry. `get()` and `set()` count
as uses; `peek()`, `has()` and iteration do not. `get()`, `peek()`,
`has()`, `set()` and `delete()` take constant time. With a `maxWeight`, one
call to `set()` can evict several entries, but each entry is only evicted once,
so `set()` takes amortized constant time.

#### `new LRUCache(options)`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `capacity` {integer} The maximum number of entries, from `1` to
    `2 ** 30`. Memory is allocated as entries are added, not up front.
    Required unless `maxWeight` is given. **Default:** `2 ** 30` when
    `maxWeight` is given.
  * `maxWeight` {integer} The maximum total weight of the entries, from `1` to
    `Number.MAX_SAFE_INTEGER`. **Default:** `undefined`, for no limit.
  * `weigh` {Function} Returns the weight of an entry, a non-negative integer.
    Required when `maxWeight` is given, and not allowed otherwise.
    * `value` {any}
    * `key` {any}
  * `ttl` {number} The number of milliseconds after which an entry expires,
    from when it was last set. A number greater than `0`. **Default:**
    `Infinity`, which means that entries do not expire.
  * `ttlUnit` {string} `'milliseconds'`, or `'generations'` for a `ttl` that is
    a positive integer number of generations. **Default:** `'milliseconds'`.
  * `advanceEvery` {integer} The number of changes to the cache after which it
    advances to the next generation, at least `1`. Only allowed with
    `ttlUnit: 'generations'`. **Default:** `undefined`, to advance only when
    `advance()` is called.
  * `weakCapacity` {integer} The maximum number of evicted entries to remember
    with a {WeakRef}, so that `get()` can revive them, from `0` to `2 ** 30`.
    **Default:** `0`.
  * `onEvict` {Function} Called when a value leaves the cache.
    * `value` {any}
    * `key` {any}
    * `reason` {string} `'evict'`, `'expire'`, `'delete'`, `'set'` or
      `'clear'`.

#### `lruCache.advance([count])`

<!-- YAML
added: REPLACEME
-->

* `count` {integer} The number of generations to advance, at least `1`.
  **Default:** `1`.
* Returns: {integer} The new generation.

Advances the generation of a cache with `ttlUnit: 'generations'`. Throws
[`ERR_INVALID_STATE`][] for other caches.

#### `lruCache.capacity`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The maximum number of entries.

#### `lruCache.clear()`

<!-- YAML
added: REPLACEME
-->

Removes all entries.

#### `lruCache.delete(key)`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* Returns: {boolean} `true` when an entry that had not expired was removed.

#### `lruCache.entries()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} `[key, value]` pairs, from the most to the least
  recently used.

`lruCache[Symbol.iterator]()` is the same function.

#### `lruCache.forEach(callback[, thisArg])`

<!-- YAML
added: REPLACEME
-->

* `callback` {Function}
  * `value` {any}
  * `key` {any}
  * `cache` {LRUCache}
* `thisArg` {any}

Calls `callback` for each entry, from the most to the least recently used.

#### `lruCache.generation`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The current generation, which starts at `0`.
`clear()` does not reset it.

#### `lruCache.get(key)`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* Returns: {any} The value, or `undefined` when there is no entry for `key`
  or it has expired.

Marks the entry as the most recently used. Reading an entry does not extend
its `ttl`. With a `weakCapacity`, an evicted entry whose value is still alive is
added to the cache again.

#### `lruCache.has(key)`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* Returns: {boolean} `true` when there is an entry for `key` that has not
  expired.

Does not mark the entry as used.

#### `lruCache.keys()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The keys, from the most to the least recently used.

#### `lruCache.maxWeight`

<!-- YAML
added: REPLACEME
-->

* Type: {integer|undefined}

The maximum total weight of the entries, or `undefined` when there is none.

#### `lruCache.peek(key)`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* Returns: {any} The value, or `undefined` when there is no entry for `key`
  or it has expired.

Does not mark the entry as used.

#### `lruCache.prune()`

<!-- YAML
added: REPLACEME
-->

* Returns: {integer} The number of entries removed.

Removes all expired entries. This takes time proportional to the size of the
cache. With a `weakCapacity`, it also forgets the evicted entries that have
expired or whose value has been collected, which are not counted.

#### `lruCache.set(key, value[, options])`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* `value` {any}
* `options` {Object}
  * `ttl` {number} The time after which the entry expires, in the `ttlUnit` of
    the cache: a number of milliseconds greater than `0`, a positive integer
    number of generations, or `Infinity`. **Default:** the `ttl` of the cache.
* Returns: {LRUCache} The cache.

Adds an entry, or replaces the value of an entry, and marks it as the most
recently used. The `ttl` of the entry starts again. When the cache is full
and has no entry for `key`, the least recently used entry is evicted first.
With a `maxWeight`, the least recently used entries other than this one are
evicted until its weight fits. A value that weighs more than `maxWeight` is not
stored.

#### `lruCache.size`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The number of entries, including expired entries that have not been removed
yet.

#### `lruCache.values()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The values, from the most to the least recently used.

#### `lruCache.weight`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The total weight of the entries, including expired entries that have not been
removed yet. It is `0` for a cache without a `maxWeight`.

#### `lruCache.weakCapacity`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The maximum number of evicted entries that are remembered to be revived.

### Class: `SieveCache`

<!-- YAML
added: REPLACEME
-->

A cache that uses the [SIEVE][] eviction algorithm. It has the same methods,
properties and options as [`LRUCache`][], with these differences.

The entries are kept in the order in which they were added, and each has a
visited bit. `get()` and `set()` on an existing entry only set its bit,
without moving it; `peek()`, `has()` and iteration do not. A new entry is
added as the newest, with its bit clear. To evict an entry, a hand moves from
where it stopped last time (at first, the oldest entry) towards newer
entries, clearing the bits that are set, and evicts the first entry whose
bit is clear. When the hand passes the newest entry, it continues from the
oldest. After an eviction, and when the entry at the hand is deleted, the
hand moves to the next newer entry. Evictions take amortized constant time,
because each bit that the hand clears was set by a use.

#### `new SieveCache(options)`

<!-- YAML
added: REPLACEME
-->

* `options` {Object} As for [`new LRUCache()`][].

#### `sieveCache.entries()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} `[key, value]` pairs, from the oldest to the newest.

`sieveCache[Symbol.iterator]()` is the same function.

#### `sieveCache.forEach(callback[, thisArg])`

<!-- YAML
added: REPLACEME
-->

* `callback` {Function}
  * `value` {any}
  * `key` {any}
  * `cache` {SieveCache}
* `thisArg` {any}

Calls `callback` for each entry, from the oldest to the newest.

#### `sieveCache.get(key)`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* Returns: {any} The value, or `undefined` when there is no entry for `key`
  or it has expired.

Sets the visited bit of the entry. An evicted entry that is revived is added as
the newest, with its bit clear.

#### `sieveCache.keys()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The keys, from the oldest to the newest.

#### `sieveCache.set(key, value[, options])`

<!-- YAML
added: REPLACEME
-->

* `key` {any}
* `value` {any}
* `options` {Object} As for [`lruCache.set()`][].
* Returns: {SieveCache} The cache.

Adds an entry as the newest, or replaces the value of an entry and sets its
visited bit without moving it. The `ttl` of the entry starts again. When the
cache is full and has no entry for `key`, an entry is evicted first. With a
`maxWeight`, entries other than this one are evicted until its weight fits. A
value that weighs more than `maxWeight` is not stored.

#### `sieveCache.values()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator} The values, from the oldest to the newest.

[SIEVE]: https://www.usenix.org/conference/nsdi24/presentation/zhang-yazhuo
[SameValueZero]: https://tc39.es/ecma262/#sec-samevaluezero
[`--experimental-collections`]: cli.md#--experimental-collections
[`@nodejs/collections`]: https://github.com/jasnell/node-collections
[`Array.prototype.at()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/Array/at
[`ERR_INVALID_ARG_TYPE`]: errors.md#err_invalid_arg_type
[`ERR_INVALID_STATE`]: errors.md#err_invalid_state
[`ERR_OUT_OF_RANGE`]: errors.md#err_out_of_range
[`LRUCache`]: #class-lrucache
[`RingBuffer`]: #class-ringbuffer
[`SieveCache`]: #class-sievecache
[`SlidingWindow`]: #class-slidingwindow
[`lruCache.set()`]: #lrucachesetkey-value-options
[`new LRUCache()`]: #new-lrucacheoptions
[`new RingBuffer()`]: #new-ringbufferoptions
[`new SlidingWindow()`]: #new-slidingwindowoptions
