# @nodejs/collections

Collection data structures for Node.js: the queues, caches, heaps, sorted
maps, tries and filters that applications commonly implement for themselves.

> [!WARNING]
> This module is under active development. Until 1.0.0, breaking changes may
> happen in minor releases.

## Installation

```sh
npm install @nodejs/collections
```

Node.js 24.6.0 or later is required.

## Modules

Each data structure family is its own module, loaded from a subpath of the
package:

| Module                            | Data structures                            |
| --------------------------------- | ------------------------------------------ |
| `@nodejs/collections/ringbuffer`  | Double-ended queues and bounded windows    |
| `@nodejs/collections/cache`       | LRU and SIEVE caches                       |
| `@nodejs/collections/range`       | Range sums, interval trees and range sets  |
| `@nodejs/collections/heap`        | Priority queues                            |
| `@nodejs/collections/disjointset` | Disjoint sets (union-find)                 |
| `@nodejs/collections/persistent`  | Persistent (immutable) maps, sets, lists   |
| `@nodejs/collections/sortedmap`   | Sorted maps and sets                       |
| `@nodejs/collections/linkedlist`  | Doubly linked lists                        |
| `@nodejs/collections/pool`        | Object pools                               |
| `@nodejs/collections/multimap`    | Multimaps, bidirectional maps and counters |
| `@nodejs/collections/bitset`      | Sets of small integers                     |
| `@nodejs/collections/filter`      | Bloom and binary fuse filters              |
| `@nodejs/collections/sketch`      | Distinct counts, key counts, top keys      |
| `@nodejs/collections/trie`        | Prefix trees and pattern matching          |
| `@nodejs/collections/weak`        | Weak-valued maps and iterable weak sets    |

```cjs
const { RingBuffer } = require('@nodejs/collections/ringbuffer');

const queue = new RingBuffer();
queue.push(1);
queue.push(2);
console.log(queue.shift()); // 1
```

```mjs
import { LRUCache } from '@nodejs/collections/cache';

const cache = new LRUCache({ capacity: 2 });
cache.set('a', 1);
cache.set('b', 2);
cache.set('c', 3);
console.log(cache.has('a')); // false
```

The modules share a set of conventions:

* Keys and values are compared with the SameValueZero algorithm, as in `Map`
  and `Set`.
* Structures that can be iterated have `keys()`, `values()`, `entries()`,
  `forEach()` and `[Symbol.iterator]()` methods, and their iterators are live,
  following the rules for `Map` iterators.
* The size of a structure is its `size` property, except for the weak
  collections, whose size can change at any time.
* Classes with a `Float64` prefix store numbers unboxed in typed arrays.
* Structures that are much faster when they cannot change are built from a
  mutable structure with `freeze()` or a static `from()` method.

## Documentation

See the [API reference](./doc/api.md), which starts with a guide to choosing a
structure.

The [samples](./samples/README.md) show each structure used on a realistic
task.

## Development

```sh
npm install
npm test            # Run the tests
npm run test:types  # Check the TypeScript declarations
npm run lint        # Lint the code
npm run bench       # Run the benchmarks
```

Library code uses the built-ins captured in `lib/internal/primordials.js`,
and errors and validators that match those of Node.js core, following the
conventions of Node.js core, so that it can be vendored into Node.js.

## Code of Conduct

This project follows the [Node.js Code of Conduct](./CODE_OF_CONDUCT.md).

## License

[MIT](./LICENSE)
