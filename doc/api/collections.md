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

[SameValueZero]: https://tc39.es/ecma262/#sec-samevaluezero
[`--experimental-collections`]: cli.md#--experimental-collections
[`@nodejs/collections`]: https://github.com/jasnell/node-collections
[`Array.prototype.at()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/Array/at
[`ERR_INVALID_ARG_TYPE`]: errors.md#err_invalid_arg_type
[`ERR_INVALID_STATE`]: errors.md#err_invalid_state
[`ERR_OUT_OF_RANGE`]: errors.md#err_out_of_range
[`RingBuffer`]: #class-ringbuffer
[`SlidingWindow`]: #class-slidingwindow
[`new RingBuffer()`]: #new-ringbufferoptions
[`new SlidingWindow()`]: #new-slidingwindowoptions
