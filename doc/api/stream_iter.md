# Iterable Streams

<!--introduced_in=v24.20.0-->

> Stability: 1 - Experimental – Enable this API with the [`--experimental-stream-iter`][] CLI flag.

<!-- source_link=lib/stream/iter.js -->

The `node:stream/iter` module provides a streaming API built on iterables
rather than the event-driven `Readable`/`Writable`/`Transform` class hierarchy,
or the Web Streams `ReadableStream`/`WritableStream`/`TransformStream` interfaces.

Streams are represented as {AsyncIterable} (async) or {Iterable} (sync). There
are no base classes to extend -- any
object implementing the iterable protocol can participate. Transforms are plain
functions or objects with a `transform` method.

Data flows in **batches** ({Uint8Array\[]} per iteration) to amortize the cost
of async operations.

The module implements the WinterTC [Iterable Streams API][] draft. The
classic stream interop functions ([`fromReadable()`][], [`fromWritable()`][],
[`toReadable()`][], [`toReadableSync()`][] and [`toWritable()`][]),
[`Broadcast.from()`][], [`Share.from()`][], [`SyncShare.fromSync()`][] and the
protocol symbols exported by `Stream` are Node.js extensions that are not part
of the draft.

```mjs
import { from, pull, text } from 'node:stream/iter';
import { compressGzip, decompressGzip } from 'node:zlib/iter';

// Compress and decompress a string
const compressed = pull(from('Hello, world!'), compressGzip());
const result = await text(pull(compressed, decompressGzip()));
console.log(result); // 'Hello, world!'
```

```cjs
const { from, pull, text } = require('node:stream/iter');
const { compressGzip, decompressGzip } = require('node:zlib/iter');

async function run() {
  // Compress and decompress a string
  const compressed = pull(from('Hello, world!'), compressGzip());
  const result = await text(pull(compressed, decompressGzip()));
  console.log(result); // 'Hello, world!'
}

run().catch(console.error);
```

```mjs
import { open } from 'node:fs/promises';
import { text, pipeTo } from 'node:stream/iter';
import { compressGzip, decompressGzip } from 'node:zlib/iter';

// Read a file, compress, write to another file
const src = await open('input.txt', 'r');
const dst = await open('output.gz', 'w');
await pipeTo(src.pull(), compressGzip(), dst.writer({ autoClose: true }));
await src.close();

// Read it back
const gz = await open('output.gz', 'r');
console.log(await text(gz.pull(decompressGzip(), { autoClose: true })));
```

```cjs
const { open } = require('node:fs/promises');
const { text, pipeTo } = require('node:stream/iter');
const { compressGzip, decompressGzip } = require('node:zlib/iter');

async function run() {
  // Read a file, compress, write to another file
  const src = await open('input.txt', 'r');
  const dst = await open('output.gz', 'w');
  await pipeTo(src.pull(), compressGzip(), dst.writer({ autoClose: true }));
  await src.close();

  // Read it back
  const gz = await open('output.gz', 'r');
  console.log(await text(gz.pull(decompressGzip(), { autoClose: true })));
}

run().catch(console.error);
```

## Concepts

### Byte streams

All data in this API is represented as {Uint8Array} bytes. Strings
are automatically UTF-8 encoded when passed to `from()`, `push()`, or
`pipeTo()`. This removes ambiguity around encodings and enables zero-copy
transfers between streams and native code.

Like [`Buffer.from()`][] for strings, small strings are encoded into a shared
pool: the resulting {Uint8Array} is a view of a larger {ArrayBuffer}, which
cannot be transferred.

{ArrayBuffer} and {ArrayBufferView} values are used without copying: the
resulting {Uint8Array} is a view of the same memory, so changing that memory
afterwards changes the data in the stream. Memory that another thread or the
owner of the buffer could change or resize is copied instead when it is
received: a {SharedArrayBuffer}, a resizable {ArrayBuffer}, and any view of
one (including a length-tracking view) are copied into a new fixed-length
{ArrayBuffer}, holding the bytes the value covers at that time. Bytes are
received when `from()` or `fromSync()` is called with them, when a value
yielded by a source or a transform is normalized, and when they are passed to
a writer. Receiving bytes from a detached {ArrayBuffer} throws a {TypeError}.

### Batching

Each iteration yields a **batch** -- an {Array} of {Uint8Array} chunks
({Uint8Array\[]}). Batching amortizes the cost of `await` and {Promise} creation
across multiple chunks. A consumer that processes one chunk at a time can
simply iterate the inner array:

```mjs
for await (const batch of source) {
  for (const chunk of batch) {
    handle(chunk);
  }
}
```

```cjs
async function run() {
  for await (const batch of source) {
    for (const chunk of batch) {
      handle(chunk);
    }
  }
}
```

Some iterators of this module return iterator results (`{ done, value }`
objects) that do not inherit from `Object.prototype`. Code should only rely on
their `done` and `value` properties, as `for await...of` does.

### Transforms

Transforms come in two forms:

* **Stateless** -- a function `(chunks, options) => result` called once per
  batch. Receives `Uint8Array[]` (or `null` as the flush signal) and an
  `options` object. Returns `null` (no output) or any value [`from()`][]
  accepts, such as a `Uint8Array[]` batch, a {Uint8Array}, or a string; in an
  async pipeline, it may also return a {Promise} of one.

* **Stateful** -- an object `{ transform(source, options) }` where `transform`
  is a generator (sync or async) that receives the entire upstream iterable
  and an `options` object, and yields output. This form is used for
  compression, encryption, and any transform that needs to buffer across
  batches. Each value it yields is handled like the return value of a
  stateless transform, and `null` values are skipped.

The output of a transform is normalized into a batch as [`from()`][] normalizes
a value in an async pipeline, and as [`fromSync()`][] does in a sync pipeline
([`pullSync()`][] and [`pipeToSync()`][]). Arrays and iterables are flattened,
strings are UTF-8 encoded, shared and resizable memory is copied (see
[Byte streams][]), and objects implementing
`Symbol.for('Stream.toAsyncStreamable')` or `Symbol.for('Stream.toStreamable')`
are converted via those protocols, with the same limit of 100 conversions one
after the other. In an async pipeline, nested promises (for example,
`[Promise.resolve('a')]`) are awaited and nested async iterables are read. In a
sync pipeline, promises, async iterables, and objects that implement only
`toAsyncStreamable` are rejected with a {TypeError}. Output that contains no
chunks produces no batch. How the chunks of the output are divided into
batches is not specified.

Both forms receive an `options` parameter with the following property:

* `options.signal` {AbortSignal} An AbortSignal that fires when the pipeline
  is cancelled, encounters an error, or the consumer stops reading. Transforms
  can check `signal.aborted` or listen for the `'abort'` event to perform
  early cleanup.

A stateless transform is called as a plain function, with `this` undefined.
The `transform` method of a stateful transform is called as a method of its
object.

Each transform of a pipeline receives its own `options` object, the same one
for every call of a stateless transform, so a transform can modify its
`options` without affecting other transforms. The object does not inherit
from `Object.prototype`. The signal is created when `options.signal` is
first read, so a pipeline whose transforms never read it does not create one;
until then, `signal` is an accessor property. It is the same signal for every
transform of the pipeline. Transforms passed to [`pullSync()`][] receive no
`options`.

The flush signal (`null`) is sent after the source ends, giving transforms
a chance to emit trailing data (e.g., compression footers).
It is not sent to the transforms of a consumer of a [`broadcast()`][] or
[`share()`][] that is cancelled without a reason: the consumer ends as if its
iterator's `return()` had been called.

```js
// Stateless: uppercase transform
const upper = (chunks) => {
  if (chunks === null) return null; // flush
  return chunks.map((c) => new TextEncoder().encode(
    new TextDecoder().decode(c).toUpperCase(),
  ));
};

// Stateful: line splitter
const lines = {
  transform: async function*(source) {
    let partial = '';
    for await (const chunks of source) {
      if (chunks === null) {
        if (partial) yield [new TextEncoder().encode(partial)];
        continue;
      }
      for (const chunk of chunks) {
        const str = partial + new TextDecoder().decode(chunk);
        const parts = str.split('\n');
        partial = parts.pop();
        for (const line of parts) {
          yield [new TextEncoder().encode(`${line}\n`)];
        }
      }
    }
  },
};
```

### Pull vs. push

The API supports two models:

* **Pull** -- data flows on demand. `pull()` and `pullSync()` create lazy
  pipelines that only read from the source when the consumer iterates.

* **Push** -- data is written explicitly. `push()` creates a writer/readable
  pair with backpressure. The writer pushes data in; the readable is consumed
  as an async iterable.

### Backpressure

Pull streams have natural backpressure -- the consumer drives the pace, so
the source is never read faster than the consumer can process. Push streams
need explicit backpressure because the producer and consumer run
independently. The `budget` and `backpressure` options on `push()`,
`broadcast()`, and `share()` control how this works.

#### The two-buffer model

Push streams use a two-part buffering system. Think of it like a bucket
(buffer) being filled through a hose (pending writes), with a float valve
that closes when the bucket is full:

```text
                          budget (e.g., 16384)
                                 |
    Producer                     v
       |                    +---------+
       v                    |         |
  [ write() ] ----+    +--->| buffer  |---> Consumer pulls
  [ write() ]     |    |    | (bucket)|     for await (...)
  [ write() ]     v    |    +---------+
              +--------+         ^
              | pending|         |
              | writes |    float valve
              | (hose) |    (backpressure)
              +--------+
                   ^
                   |
          'strict' mode limits this too!
```

* **Buffer (the bucket)** -- data ready for the consumer, capped at
  `budget` bytes. When the consumer pulls, it drains all buffered data
  at once into a single batch.

* **Pending writes (the hose)** -- writes waiting for buffer space. After
  the consumer drains, pending writes are promoted into the now-empty
  buffer and their promises settle.

How each policy uses these buffers:

| Policy          | Buffer limit | Pending writes limit |
| --------------- | ------------ | -------------------- |
| `'strict'`      | `budget`     | 1                    |
| `'unbounded'`   | `budget`     | Unbounded            |
| `'drop-oldest'` | `budget`     | N/A (never waits)    |
| `'drop-newest'` | `budget`     | N/A (never waits)    |

#### Strict (default)

Strict mode catches "fire-and-forget" patterns where the producer calls
`write()` without awaiting, which would cause unbounded memory growth.
It limits the buffer to `budget` bytes and the pending writes queue
to a single entry.

If you properly await each write, you can only ever have one pending
write at a time (yours), so you never hit the pending writes limit.
Unawaited writes accumulate in the pending queue and throw once it
overflows:

```mjs
import { push, text } from 'node:stream/iter';

const { writer, readable } = push({ budget: 16384 });

// Consumer must run concurrently -- without it, the first write
// that fills the buffer blocks the producer forever.
const consuming = text(readable);

// GOOD: awaited writes. The producer waits for the consumer to
// make room when the buffer is full.
for (const item of dataset) {
  await writer.write(item);
}
await writer.end();
console.log(await consuming);
```

```cjs
const { push, text } = require('node:stream/iter');

async function run() {
  const { writer, readable } = push({ budget: 16384 });

  // Consumer must run concurrently -- without it, the first write
  // that fills the buffer blocks the producer forever.
  const consuming = text(readable);

  // GOOD: awaited writes. The producer waits for the consumer to
  // make room when the buffer is full.
  for (const item of dataset) {
    await writer.write(item);
  }
  await writer.end();
  console.log(await consuming);
}

run().catch(console.error);
```

Forgetting to `await` will eventually throw:

```js
// BAD: fire-and-forget. Strict mode throws once both buffers fill.
for (const item of dataset) {
  writer.write(item); // Not awaited -- queues without bound
}
// --> throws "Backpressure violation: too many pending writes"
```

#### Unbounded

Unbounded mode caps buffered bytes at `budget` but places no limit on the
pending writes queue. Awaited writes block until the consumer makes room,
just like strict mode. The difference is that unawaited writes silently
queue forever instead of throwing -- a potential memory leak if the
producer forgets to `await`.

This is the mode that existing Node.js classic streams and Web Streams
default to. Use it when you control the producer and know it awaits
properly, or when migrating code from those APIs.

```mjs
import { push, text } from 'node:stream/iter';

const { writer, readable } = push({
  budget: 16384,
  backpressure: 'unbounded',
});

const consuming = text(readable);

// Safe -- awaited writes block until the consumer reads.
for (const item of dataset) {
  await writer.write(item);
}
await writer.end();
console.log(await consuming);
```

```cjs
const { push, text } = require('node:stream/iter');

async function run() {
  const { writer, readable } = push({
    budget: 16384,
    backpressure: 'unbounded',
  });

  const consuming = text(readable);

  // Safe -- awaited writes block until the consumer reads.
  for (const item of dataset) {
    await writer.write(item);
  }
  await writer.end();
  console.log(await consuming);
}

run().catch(console.error);
```

#### Drop-oldest

Writes never wait. When the slots buffer is full, the oldest buffered
chunk is evicted to make room for the incoming write. The consumer
always sees the most recent data. Useful for live feeds, telemetry, or
any scenario where stale data is less valuable than current data.

```mjs
import { push } from 'node:stream/iter';

// Keep only the most recent ~16 KB of readings
const { writer, readable } = push({
  budget: 16384,
  backpressure: 'drop-oldest',
});
```

```cjs
const { push } = require('node:stream/iter');

// Keep only the most recent ~16 KB of readings
const { writer, readable } = push({
  budget: 16384,
  backpressure: 'drop-oldest',
});
```

#### Drop-newest

Writes never wait. When the slots buffer is full, the incoming write is
silently discarded. The consumer processes what is already buffered
without being overwhelmed by new data. Useful for rate-limiting or
shedding load under pressure.

```mjs
import { push } from 'node:stream/iter';

// Accept up to 16 KB of buffered data; discard anything beyond that
const { writer, readable } = push({
  budget: 16384,
  backpressure: 'drop-newest',
});
```

```cjs
const { push } = require('node:stream/iter');

// Accept up to 16 KB of buffered data; discard anything beyond that
const { writer, readable } = push({
  budget: 16384,
  backpressure: 'drop-newest',
});
```

### Writer interface

A writer is any object conforming to the Writer interface. Only `write()` is
required; all other methods are optional.

Writer arguments use Web IDL conversion semantics. A chunk is a string, which
is UTF-8 encoded, or an {ArrayBuffer}, {SharedArrayBuffer}, or
{ArrayBufferView} (such as a {Buffer}, {DataView}, or any typed array), which
is written as its bytes (see [Byte streams][]). Any other value is converted to
a `USVString` and then UTF-8 encoded. `writev()` and
`writevSync()` accept any iterable object whose values can be converted to
chunks. Writer option dictionaries treat `null` as an empty dictionary and
ignore unknown members.

Arguments are converted before the write itself starts. If the conversion runs
user code (for example a `toString()` method, or the iterator of a `writev()`
argument) that writes to the same writer, those writes are ordered before the
write whose argument is being converted, and they count against the same
backpressure limits.

After `end()` or `endSync()` has been called, and until all buffered data has
been consumed, the writer is _closing_. While closing, `canWrite` is `null`,
`write()` and `writev()` reject with a `TypeError`, `writeSync()` and
`writevSync()` return `false`, `endSync()` returns `-1`, and calling `end()`
again returns the same promise as the first call.

Each async method has a synchronous `*Sync` counterpart designed for a
try-fallback pattern: attempt the fast synchronous path first, and fall back
to the async version only when the synchronous call indicates it could not
complete:

```mjs
if (!writer.writeSync(chunk)) await writer.write(chunk);
if (!writer.writevSync(chunks)) await writer.writev(chunks);
if (writer.endSync() < 0) await writer.end();
writer.fail(err);  // Always synchronous, no fallback needed
```

#### `writer.canWrite`

* {boolean|null}

Returns `true` if the slots buffer has physical capacity (buffered data is
below the configured byte budget), `false` if the budget is exhausted, or
`null` if the writer is closed or the consumer has disconnected.

This reports physical capacity independently of the backpressure policy. With
`'drop-oldest'` or `'drop-newest'`, writes still complete when this is `false`
by evicting buffered data or discarding the incoming data, respectively.

This is a hint, not a guarantee: the state can change between the check and
the write. Use [`ondrain()`][] to wait for capacity rather than polling.

#### `writer.end([options])`

* `options` {Object}
  * `signal` {AbortSignal} Cancel just this operation. The signal cancels only
    the pending `end()` call; it does not fail the writer itself.
* Returns: {Promise} Fulfills with the total number of bytes written.

Signals that no more data will be written. Writes already waiting for buffer
space remain ordered before the end of the stream, while later writes fail. If
data is outstanding, the returned promise fulfills after the consumer pulls
`done: true` beyond the final batch, or once the consumer has read the final
batch and then stops reading (for example, it breaks out of a `for await`
loop): all the data has been delivered. If the consumer stops before reading
all the data, the promise rejects. If no data is buffered or pending, the
writer closes immediately.

#### `writer.endSync()`

* Returns: {number} Total bytes written, or `-1` if ending cannot complete
  synchronously.

Synchronous variant of `writer.end()`. A return value of `-1` only indicates
that the operation could not complete synchronously; no assumption can be made
about whether closing has started or why it could not complete. Use the
try-fallback pattern to await completion:

```cjs
const result = writer.endSync();
if (result < 0) {
  writer.end();
}
```

#### `writer.fail([reason])`

* `reason` {any}

Put the writer into a terminal error state. If the writer is already closed
or errored, this is a no-op. Unlike `write()` and `end()`, `fail()` is
unconditionally synchronous because failing a writer is a pure state
transition with no async work to perform. The reason is stored and propagated
without modification. For the writers created by [`push()`][],
[`broadcast()`][], [`duplex()`][], [`fromWritable()`][],
[`filehandle.writer()`][], and a QUIC [`stream.writer`][], if `reason` is
omitted or `undefined`, the reason is an `AbortError` {DOMException}: later
writes, `end()`, consumers, and `writer.signal` all see that error. Other
falsy reasons, such as `null`, are kept as given.

#### `writer.signal`

<!-- YAML
added: v27.0.0-alpha.1.0.0
-->

* {AbortSignal}

An {AbortSignal} that aborts when the writer stops accepting data for any
reason other than `end()` or `endSync()`. It lets a producer that is not
currently writing learn that it should stop. This property is optional: a
writer that is not created by this module may not have it.

The writers created by [`push()`][], [`broadcast()`][], and [`duplex()`][]
have it. Their signal aborts:

* when the consumer stops reading (for example, it breaks out of a
  `for await` loop, or its iterator's `return()` or `throw()` is called). The
  reason is the error that later writes reject with: an `ERR_INVALID_STATE`
  `TypeError` when the consumer stopped with `return()` or `throw()`, or the
  error of a transform that threw.
* when `writer.fail()` is called, including by an aborted `signal` option of
  `push()`, `broadcast()`, or `duplex()`. The reason is the `fail()` reason:
  if `fail()` was called with no argument, the `AbortError` {DOMException}
  that the writer was failed with.
* for a `broadcast()` writer that is open or closing, when
  [`broadcast.cancel()`][] is called. The reason is the cancel reason, or an
  `ERR_INVALID_STATE` `TypeError` if none is given: the same value that the
  pending writes reject with.

The signal is aborted once the writer's state, pending writes, `end()` promise,
and drain waiters are updated, so abort listeners observe the stopped writer.
A writer that closes normally never aborts its signal.

Every access returns the same {AbortSignal}. It is created on first access, so
a writer whose `signal` is never read does not create one. If the writer has
already stopped when `signal` is first read, the signal is created already
aborted, with the same reason.

```mjs
import { push } from 'node:stream/iter';

const { writer, readable } = push();

// Stop producing when the writer stops, e.g. because the consumer did.
const timer = setInterval(() => writer.writeSync('tick'), 100);
writer.signal.addEventListener('abort', () => clearInterval(timer));

for await (const batch of readable) {
  break; // Aborts writer.signal, which clears the interval.
}
```

```cjs
const { push } = require('node:stream/iter');

async function run() {
  const { writer, readable } = push();

  // Stop producing when the writer stops, e.g. because the consumer did.
  const timer = setInterval(() => writer.writeSync('tick'), 100);
  writer.signal.addEventListener('abort', () => clearInterval(timer));

  for await (const batch of readable) {
    break; // Aborts writer.signal, which clears the interval.
  }
}

run().catch(console.error);
```

#### `writer[Symbol.asyncDispose]()`

If the writer is open, calls `writer.fail()`. If the writer is closing after
`end()` or `endSync()`, waits for buffered data to drain. If the writer is
already closed or errored, resolves immediately.

#### `writer.write(chunk[, options])`

* `chunk` {string|ArrayBuffer|SharedArrayBuffer|ArrayBufferView}
* `options` {Object}
  * `signal` {AbortSignal} Cancel just this write operation. The signal cancels
    only the pending `write()` call; it does not fail the writer itself.
* Returns: {Promise} Fulfills with `undefined` when buffer space is available.

Write a chunk.

#### `writer.writeSync(chunk)`

* `chunk` {string|ArrayBuffer|SharedArrayBuffer|ArrayBufferView}
* Returns: {boolean} `true` if the write was accepted, `false` if the
  buffer is full.

Synchronous write. Does not block; returns `false` if backpressure is active.

#### `writer.writev(chunks[, options])`

* `chunks` {Iterable} of {string|ArrayBuffer|SharedArrayBuffer|ArrayBufferView}
  values
* `options` {Object}
  * `signal` {AbortSignal} Cancel just this write operation. The signal cancels
    only the pending `writev()` call; it does not fail the writer itself.
* Returns: {Promise}

Write multiple chunks as a single batch.

#### `writer.writevSync(chunks)`

* `chunks` {Iterable} of {string|ArrayBuffer|SharedArrayBuffer|ArrayBufferView}
  values
* Returns: {boolean} `true` if the write was accepted, `false` if the
  buffer is full.

Synchronous batch write.

## The `stream/iter` module

Most functions are available both as named exports and as properties of the
`Stream` namespace object. The classic stream adapters (`fromReadable()`,
`fromWritable()`, `toReadable()`, `toReadableSync()`, and `toWritable()`) and
the static helper objects (`Broadcast`, `Share`, and `SyncShare`) are named
exports only.

```mjs
// Named exports
import { from, pull, bytes, Stream } from 'node:stream/iter';

// Namespace access
Stream.from('hello');
```

Options dictionaries defined by the Iterable Streams API use Web IDL
conversion semantics. `null` is treated as an empty dictionary, unknown
members are ignored, and known members are converted to their declared types
before the operation runs. Conversion failures use Node.js error codes such as
`ERR_INVALID_ARG_TYPE`, `ERR_INVALID_ARG_VALUE`, and `ERR_OUT_OF_RANGE`.

```cjs
// Named exports
const { from, pull, bytes, Stream } = require('node:stream/iter');

// Namespace access
Stream.from('hello');
```

Including the `node:` prefix on the module specifier is optional.

## Sources

### `from(input)`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `input` {string|ArrayBuffer|ArrayBufferView|Iterable|AsyncIterable|Object}
  Must not be `null` or `undefined`.
* Returns: {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}.

Create an async byte stream from the given input. Strings are UTF-8 encoded.
`ArrayBuffer` and `ArrayBufferView` values are wrapped as `Uint8Array`, or
copied if they are shared or resizable (see [Byte streams][]). Arrays
and iterables in `input` are recursively flattened and normalized. Flattened
values may be split across implementation-defined bounded batches.

Objects implementing `Symbol.for('Stream.toAsyncStreamable')` or
`Symbol.for('Stream.toStreamable')` are converted via those protocols. The
`toAsyncStreamable` protocol takes precedence over `toStreamable`, which takes
precedence over the iteration protocols (`Symbol.asyncIterator`,
`Symbol.iterator`). A value that needs more than 100 of these conversions one
after the other (for example, an object whose conversion returns the object
itself) is rejected with a `RangeError` whose code is `ERR_INVALID_ARG_VALUE`.

The readable of a [`push()`][] stream without transforms, the iterables
returned by [`fromReadable()`][], and the results of `from()` itself already
yield normalized batches, so `from()` returns them unchanged.

Calls to the iterator's `next()` and `throw()` are handled in order: a call
made while an earlier one is pending (for example, while a promise in `input`
is awaited) waits for it. `return()` does not wait: every `next()` call still
pending fulfills with `{ done: true, value: undefined }` at once, every
`throw()` call still waiting rejects with its argument, `return()` fulfills at
once, and the iterator of `input` (and of any nested iterable being read) is
closed by calling its `return()` without waiting for it to settle. Results
that arrive later are discarded, and later `next()` calls fulfill with
`{ done: true, value: undefined }`.

A `throw(error)` call therefore waits until the `next()` calls made before it
have settled: they fulfill or reject as they would have, not with `error`.
It then closes the iterator of `input` as `return()` would, ignoring an error
from closing it, and rejects with `error`. If the pending `next()` never
settles, for example because `input` never produces another value, neither
does `throw()`: call `return()` to stop reading at once.

```mjs
import { Buffer } from 'node:buffer';
import { from, text } from 'node:stream/iter';

console.log(await text(from('hello')));       // 'hello'
console.log(await text(from(Buffer.from('hello')))); // 'hello'
```

```cjs
const { Buffer } = require('node:buffer');
const { from, text } = require('node:stream/iter');

async function run() {
  console.log(await text(from('hello')));       // 'hello'
  console.log(await text(from(Buffer.from('hello')))); // 'hello'
}

run().catch(console.error);
```

### `fromSync(input)`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `input` {string|ArrayBuffer|ArrayBufferView|Iterable|Object}
  Must not be `null` or `undefined`.
* Returns: {Iterable} whose chunks return {Uint8Array\[]}

Synchronous version of [`from()`][]. Returns a sync iterable. Cannot accept
async iterables or promises. Objects implementing
`Symbol.for('Stream.toStreamable')` are converted via that protocol (takes
precedence over `Symbol.iterator`). The `toAsyncStreamable` protocol is not
used: an object that implements only `Symbol.for('Stream.toAsyncStreamable')`
is rejected with a `TypeError`, and an object that also implements
`Symbol.for('Stream.toStreamable')` or `Symbol.iterator` is converted through
those.

```mjs
import { fromSync, textSync } from 'node:stream/iter';

console.log(textSync(fromSync('hello'))); // 'hello'
```

```cjs
const { fromSync, textSync } = require('node:stream/iter');

console.log(textSync(fromSync('hello'))); // 'hello'
```

## Pipelines

### `pipeTo(source[, ...transforms], writer[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable|Iterable} The data source.
* `...transforms` {Function|Object} Zero or more transforms to apply.
* `writer` {Object} Destination with `write(chunk)` method.
* `options` {Object}
  * `signal` {AbortSignal} Abort the pipeline. Aborting fails the destination
    writer unless `preventFail` is `true`. The signal is passed to the
    writer's `write()`, `writev()` and `end()` in an options object, the same
    object for every call.
  * `preventClose` {boolean} If `true`, do not call `writer.end()` when
    the source ends. **Default:** `false`.
  * `preventFail` {boolean} If `true`, do not call `writer.fail()` on
    error. **Default:** `false`.
* Returns: {Promise} Fulfills with the total number of bytes written.

Pipe a source through transforms into a writer. If the writer has a
`writev(chunks)` method, entire batches are passed in a single call (enabling
scatter/gather I/O).

If the writer implements the optional `*Sync` methods (`writeSync`, `writevSync`,
`endSync`), `pipeTo()` will attempt to use the synchronous methods
first as a fast path, and fall back to the async versions only when the sync
methods indicate they cannot complete (e.g., backpressure or waiting for the
next tick). `fail()` is always called synchronously.

When the pipe fails, `writer.fail()` is called with the error (unless
`preventFail` is `true`) only if the writer is still open. A writer whose
`canWrite` is `null` because it is closing (for example, because another
producer called `writer.end()`), closed, or errored is left as it is, so that
a closing writer can still deliver its data. The returned promise rejects with
the error either way. A writer that was open when `pipeTo()` called its
`endSync()` or `end()` is closing because of the pipe, so an error after that,
for example `signal` aborting while `end()` is pending, still fails it.

```mjs
import { from, pipeTo } from 'node:stream/iter';
import { compressGzip } from 'node:zlib/iter';
import { open } from 'node:fs/promises';

const fh = await open('output.gz', 'w');
const totalBytes = await pipeTo(
  from('Hello, world!'),
  compressGzip(),
  fh.writer({ autoClose: true }),
);
```

```cjs
const { from, pipeTo } = require('node:stream/iter');
const { compressGzip } = require('node:zlib/iter');
const { open } = require('node:fs/promises');

async function run() {
  const fh = await open('output.gz', 'w');
  const totalBytes = await pipeTo(
    from('Hello, world!'),
    compressGzip(),
    fh.writer({ autoClose: true }),
  );
}

run().catch(console.error);
```

### `pipeToSync(source[, ...transforms], writer[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} The sync data source.
* `...transforms` {Function|Object} Zero or more sync transforms.
* `writer` {Object} Destination with a `writeSync(chunk)` method.
* `options` {Object}
  * `failOnIncompleteClose` {boolean} If `true`, call `writer.fail()` when
    `writer.endSync()` cannot close the writer synchronously. Ignored when
    `preventFail` is `true`. This option is a Node.js extension.
    **Default:** `false`.
  * `preventClose` {boolean} **Default:** `false`.
  * `preventFail` {boolean} **Default:** `false`.
* Returns: {number} Total bytes written.

Synchronous version of [`pipeTo()`][]. The `source`, all transforms, and the
`writer` must be synchronous. Cannot accept async iterables or promises.

The `writer` must have a `writeSync()` method. The other methods are
optional: `writevSync()` is used for batches of more than one chunk if it is
present, `endSync()` is called to close the writer (unless `preventClose` is
`true`), and `fail()` is called if the pipe fails (unless `preventFail` is
`true`). A writer without `endSync()` is not closed.

`pipeToSync()` never falls back to the asynchronous writer methods. If
`writer.endSync()` returns `-1` because the writer cannot close synchronously
(for example, a `push()` writer whose consumer has not read all of the data
yet), `pipeToSync()` throws `ERR_INVALID_STATE`. All of the data was accepted
by then, so by default the writer is not failed: it can still be closed, for
example with `await writer.end()`. If the writer cannot be closed any other
way (for example, it has no `end()` method), or the caller will not close it,
set `failOnIncompleteClose` to fail it with the thrown error instead.

If `writeSync()` or `writevSync()` returns `false`, `pipeToSync()` throws an
`ERR_OUT_OF_RANGE` `RangeError`, since the writer's byte budget is exhausted.
When a write is refused, or `endSync()` returns `-1`, because the writer has
stopped (for example, it was failed, or its consumer stopped reading),
`pipeToSync()` instead throws the reason the writer stopped: if
[`writer.signal`][] is an aborted {AbortSignal}, its `reason` is thrown in place
of the `RangeError` or `TypeError`. `writer.signal` is read only in these cases,
so a writer that creates it lazily does not create it for a pipe that succeeds.

If a write is refused by a writer that has not stopped but whose `canWrite` is
`null` because it is closed or closing, `pipeToSync()` throws an
`ERR_INVALID_STATE` `TypeError` saying that the writer is closed, instead of
the `RangeError`. `canWrite` is read only once a write was refused.

As for [`pipeTo()`][], only a writer that is still open is failed when the
pipe fails: a writer that is closing, closed, or errored is left as it is, and
`pipeToSync()` throws the error. `failOnIncompleteClose` is an explicit
request, so it still fails a writer that `endSync()` left closing.

### `pull(source[, ...transforms][, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable|Iterable} The data source.
* `...transforms` {Function|Object} Zero or more transforms to apply.
* `options` {Object}
  * `signal` {AbortSignal} Abort the pipeline.
* Returns: {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}

Create a lazy async pipeline. Source conversion and streamable protocol
dispatch occur when `pull()` is called, but data is not read from `source`
until the returned iterable is consumed. Transforms are applied in order.

When `signal` aborts, the pending read (or the next one) rejects with
`signal.reason`, and so does every later read. If `signal` is already aborted,
`pull()` still returns an iterable; reading from it rejects with
`signal.reason` without reading from `source`. Once the iterator's `return()`
has been called, or a `throw()` has run (see below), reads fulfill with
`{ done: true, value: undefined }` instead. The same applies to the consumers
that [`broadcast.push()`][] and [`share.pull()`][] create with a `signal` that
is already aborted.

If the iterator's `return()` is called while a read is pending, the
transforms' `signal` is aborted, the pending read (and any read queued after
it) fulfills with `{ done: true, value: undefined }` at once, as does
`return()`, and the iterators of the stateful transforms and then the
source's are closed, outermost first, by calling their `return()` without
waiting for it to settle. The same order is used when `signal` aborts while a
read is pending. A result that
arrives later is discarded, and later reads fulfill with
`{ done: true, value: undefined }`. No transform receives the flush signal
(`null`) once `return()` has been called, even if the source ends afterwards.

The iterator's `throw(error)` is handled in order with `next()`, as for
[`from()`][]: it waits until the reads made before it have settled, which
fulfill or reject as they would have, not with `error`. It then stops the
pipeline as a `return()` made at that time would (the transforms' `signal`
aborts with an `AbortError` {DOMException}, and the transforms and the source
are closed, errors from closing them ignored), and rejects with `error`. Later
reads fulfill with `{ done: true, value: undefined }`. A `return()` made while
a `throw()` waits stops the pipeline at once: the pending reads fulfill with
`{ done: true, value: undefined }`, and the `throw()` rejects with its
argument.

```mjs
import { from, pull, text } from 'node:stream/iter';

const asciiUpper = (chunks) => {
  if (chunks === null) return null;
  return chunks.map((c) => {
    for (let i = 0; i < c.length; i++) {
      c[i] -= (c[i] >= 97 && c[i] <= 122) * 32;
    }
    return c;
  });
};

const result = pull(from('hello'), asciiUpper);
console.log(await text(result)); // 'HELLO'
```

```cjs
const { from, pull, text } = require('node:stream/iter');

const asciiUpper = (chunks) => {
  if (chunks === null) return null;
  return chunks.map((c) => {
    for (let i = 0; i < c.length; i++) {
      c[i] -= (c[i] >= 97 && c[i] <= 122) * 32;
    }
    return c;
  });
};

async function run() {
  const result = pull(from('hello'), asciiUpper);
  console.log(await text(result)); // 'HELLO'
}

run().catch(console.error);
```

Using an `AbortSignal`:

```mjs
import { pull } from 'node:stream/iter';

const ac = new AbortController();
const result = pull(source, transform, { signal: ac.signal });
ac.abort(); // Pipeline throws AbortError on next iteration
```

```cjs
const { pull } = require('node:stream/iter');

const ac = new AbortController();
const result = pull(source, transform, { signal: ac.signal });
ac.abort(); // Pipeline throws AbortError on next iteration
```

### `pullSync(source[, ...transforms])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} The sync data source.
* `...transforms` {Function|Object} Zero or more sync transforms.
* Returns: {Iterable} whose chunks return {Uint8Array\[]}

Synchronous version of [`pull()`][]. Source conversion and streamable protocol
dispatch occur when `pullSync()` is called. All transforms must be synchronous.

## Push streams

### `push([...transforms][, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `...transforms` {Function|Object} Optional transforms applied to the
  readable side.
* `options` {Object}
  * `budget` {number} Maximum number of buffered bytes before
    backpressure is applied. Must be a positive integer.
    **Default:** `16384`.
  * `backpressure` {string} Backpressure policy: `'strict'`, `'unbounded'`,
    `'drop-oldest'`, or `'drop-newest'`. **Default:** `'strict'`.
  * `signal` {AbortSignal} Abort the stream. The signal remains active while
    buffered data drains after `writer.end()`; aborting during that time fails
    the writer and rejects the pending `end()` promise.
* Returns: {Object}
  * `writer` {Writable} The writer side.
  * `readable` {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}

Create a push stream with backpressure. The writer pushes data in; the
readable side is consumed as an async iterable.

```mjs
import { push, text } from 'node:stream/iter';

const { writer, readable } = push();

// Producer and consumer must run concurrently. With strict backpressure
// (the default), awaited writes block until the consumer reads.
const producing = (async () => {
  await writer.write('hello');
  await writer.write(' world');
  await writer.end();
})();

console.log(await text(readable)); // 'hello world'
await producing;
```

```cjs
const { push, text } = require('node:stream/iter');

async function run() {
  const { writer, readable } = push();

  // Producer and consumer must run concurrently. With strict backpressure
  // (the default), awaited writes block until the consumer reads.
  const producing = (async () => {
    await writer.write('hello');
    await writer.write(' world');
    await writer.end();
  })();

  console.log(await text(readable)); // 'hello world'
  await producing;
}

run().catch(console.error);
```

The writer returned by `push()` conforms to the \[Writer interface]\[].

Zero-length chunks are accepted without being buffered: they are not delivered
to the consumer, and `writeSync()` and `write()` report success for them even
when backpressure is active.

Calling `throw(error)` on the readable's iterator waits until the reads made
before it have settled: they get the data written, the end, or the writer's
error, as they would have. It then stops the consumer as `return()` does, and
rejects with `error`. The writer sees the consumer stop as after `return()`,
not `error`: its pending and later writes reject with an `ERR_INVALID_STATE`
`TypeError`, `writer.signal` aborts with that error, and drain waiters resolve
with `false`. Later reads fulfill with `{ done: true, value: undefined }`. With
no read pending, `throw()` acts at once; a `return()` made while it waits
settles the pending reads with `{ done: true, value: undefined }`, and the
`throw()` then rejects with `error`.

When `readable` has transforms, its iterator's `return()` stops them as
[`pull()`][]'s `return()` does: their `signal` is aborted, a pending read
fulfills with `{ done: true, value: undefined }` at once, later reads report
the end, and no transform receives the flush signal (`null`). The writer is
then cancelled, as when a consumer without transforms stops reading.

## Duplex channels

### `duplex([options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `options` {Object}
  * `budget` {number} Buffer size in bytes for both directions.
    Must be a positive integer, even if `a` and `b` both override it.
    **Default:** `16384`.
  * `backpressure` {string} Policy for both directions.
    **Default:** `'strict'`.
  * `signal` {AbortSignal} Cancellation signal for both channels.
  * `a` {Object} Options specific to the A-to-B direction. Overrides
    shared options.
    * `budget` {number}
    * `backpressure` {string}
  * `b` {Object} Options specific to the B-to-A direction. Overrides
    shared options.
    * `budget` {number}
    * `backpressure` {string}
* Returns: {Array} A pair `[channelA, channelB]` of duplex channels.

Create a pair of connected duplex channels for bidirectional communication,
similar to `socketpair()`. Data written to one channel's writer appears in
the other channel's readable.

Each channel has:

* `writer` — a \[Writer interface]\[] object for sending data to the peer.
* `readable` — an {AsyncIterable} for reading data from the peer.
* `close()` — close this end of the channel gracefully (idempotent). The
  returned promise fulfills once the peer has read everything written to
  `writer`, and rejects if `writer` is errored.
* `abort([reason])` — close this end of the channel at once with an error,
  without waiting for the peer. See [`channel.abort()`][].
* `[Symbol.asyncDispose]()` — async dispose support for `await using`. Calls
  `close()`.

```mjs
import { duplex, text } from 'node:stream/iter';

const [client, server] = duplex();

// Server echoes back
const serving = (async () => {
  for await (const chunks of server.readable) {
    await server.writer.writev(chunks);
  }
  await server.writer.end();
})();

await client.writer.write('hello');
await client.writer.end();

console.log(await text(client.readable)); // 'hello'
await serving;
```

```cjs
const { duplex, text } = require('node:stream/iter');

async function run() {
  const [client, server] = duplex();

  // Server echoes back
  const serving = (async () => {
    for await (const chunks of server.readable) {
      await server.writer.writev(chunks);
    }
    await server.writer.end();
  })();

  await client.writer.write('hello');
  await client.writer.end();

  console.log(await text(client.readable)); // 'hello'
  await serving;
}

run().catch(console.error);
```

#### `channel.abort([reason])`

<!-- YAML
added: v27.0.0-alpha.1.0.0
-->

* `reason` {any} **Default:** a new `AbortError` {DOMException}.
* Returns: {Promise} Fulfills with `undefined`.

Close this end of the duplex channel at once with an error. `abort()` fails
this end's `writer` with `reason`, and stops this end's `readable`: it yields
no more data, and the peer's writer is errored with `reason`, so the peer's
pending and later writes and its [`ondrain()`][] waiters reject with `reason`.
If either writer has already closed, it is not affected. If the peer's writer
is closing and this end has already read all of its data, the peer's writer
closes instead, as when a consumer stops reading after the final batch (see
[`writer.end()`][]). Data already written
to this end's `writer` is still delivered to the peer before it observes
`reason`, as for `writer.fail()`.

`abort()` does not wait for the peer, and the returned promise is already
fulfilled. Calling `abort()` again has no effect. A pending `close()` promise
rejects with `reason` (it fulfills if the writer had already closed), and
`close()` called after `abort()` returns that same promise. If `close()` was
not called before `abort()`, `close()` returns a promise that fulfills with
`undefined`, so that an `await using` declaration disposing an aborted channel
does not throw.

```mjs
import { duplex } from 'node:stream/iter';

const [client, server] = duplex();
await using channel = client;

await channel.writer.write('request');
// Give up without waiting for the server to read.
await channel.abort(new Error('timed out'));

try {
  for await (const batch of server.readable);
} catch (err) {
  console.log(err.message); // 'timed out'
}
```

```cjs
const { duplex } = require('node:stream/iter');

async function run() {
  const [client, server] = duplex();
  await using channel = client;

  await channel.writer.write('request');
  // Give up without waiting for the server to read.
  await channel.abort(new Error('timed out'));

  try {
    for await (const batch of server.readable);
  } catch (err) {
    console.log(err.message); // 'timed out'
  }
}

run().catch(console.error);
```

## Consumers

### `array(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable|Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `signal` {AbortSignal}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Promise} Fulfills with an array of `Uint8Array` objects.

Collect all chunks as an array of `Uint8Array` values (without concatenating).

### `arrayBuffer(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable|Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `signal` {AbortSignal}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Promise} Fulfills with an `ArrayBuffer` object.

Collect all bytes into an `ArrayBuffer`.

### `arrayBufferSync(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {ArrayBuffer}

Synchronous version of [`arrayBuffer()`][].

### `arraySync(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Uint8Array\[]}

Synchronous version of [`array()`][].

### `bytes(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable|Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `signal` {AbortSignal}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Promise} Fulfills with an `Uint8Array` object.

Collect all bytes from a stream into a single `Uint8Array`.

```mjs
import { from, bytes } from 'node:stream/iter';

const data = await bytes(from('hello'));
console.log(data); // Uint8Array(5) [ 104, 101, 108, 108, 111 ]
```

```cjs
const { from, bytes } = require('node:stream/iter');

async function run() {
  const data = await bytes(from('hello'));
  console.log(data); // Uint8Array(5) [ 104, 101, 108, 108, 111 ]
}

run().catch(console.error);
```

### `bytesSync(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Uint8Array}

Synchronous version of [`bytes()`][].

### `dump(source[, options])`

<!-- YAML
added: v26.12.0
-->

* `source` {AsyncIterable|Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `signal` {AbortSignal}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    read exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Promise} Fulfills with `undefined`.

Read a source to completion, discarding every chunk. Unlike the other
consumers, `dump()` retains nothing. Memory tops-out at a single batch no
matter how much data the source produces.

Use this to consume a stream when the content doesn't matter. For example, A
QUIC stream only returns flow-control credit to the peer as its data is
consumed, so a receiver that does not want the payload must still read it to
completion.

If the source errors part-way through, the returned promise rejects with that
error.

There is no default `limit`. `dump()` reads until the source is exhausted
unless a limit is specified. When a limit is configured and the source exceeds
it, the promise rejects and the source is cancelled. A partial dump is never
reported as success.

```mjs
import { dump, from, pull, tap } from 'node:stream/iter';

// Count the bytes flowing through a stream without retaining any of them.
let bytesSeen = 0;
const counter = tap((chunks) => {
  for (const chunk of chunks) bytesSeen += chunk.byteLength;
});

await dump(pull(from('hello world'), counter));
console.log(bytesSeen); // 11
```

```cjs
const { dump, from, pull, tap } = require('node:stream/iter');

async function run() {
  // Count the bytes flowing through a stream without retaining any of them.
  let bytesSeen = 0;
  const counter = tap((chunks) => {
    for (const chunk of chunks) bytesSeen += chunk.byteLength;
  });

  await dump(pull(from('hello world'), counter));
  console.log(bytesSeen); // 11
}

run().catch(console.error);
```

### `dumpSync(source[, options])`

<!-- YAML
added: v26.12.0
-->

* `source` {Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    read exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {undefined}

Synchronous version of [`dump()`][]. Throws `ERR_INVALID_ARG_TYPE` if `source`
is not synchronously iterable.

### `text(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable|Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `encoding` {string} Text encoding. **Default:** `'utf-8'`.
  * `signal` {AbortSignal}
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {Promise} Fulfills with a `string`.

Collect all bytes and decode as text.

```mjs
import { from, text } from 'node:stream/iter';

console.log(await text(from('hello'))); // 'hello'
```

```cjs
const { from, text } = require('node:stream/iter');

async function run() {
  console.log(await text(from('hello'))); // 'hello'
}

run().catch(console.error);
```

### `textSync(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `encoding` {string} **Default:** `'utf-8'`.
  * `limit` {number} Maximum number of bytes to consume. If the total bytes
    collected exceeds limit, an `ERR_OUT_OF_RANGE` error is thrown
* Returns: {string}

Synchronous version of [`text()`][].

## Utilities

### `ondrain(drainable)`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `drainable` {Object|Function} An object (or function) implementing the
  drainable protocol.
* Returns: {Promise|null}

Wait for a drainable writer to regain physical buffer capacity. Returns `null`
if the object does not implement the drainable protocol, or a promise that
fulfills with `true` when buffered data falls below the byte budget.

For writers using `'drop-oldest'` or `'drop-newest'`, this waits for physical
capacity even though writes do not block. This allows producers to avoid data
loss by waiting before writing.

```mjs
import { push, ondrain, text } from 'node:stream/iter';

const { writer, readable } = push({ budget: 16384 });
const chunk = new Uint8Array(8192);  // 8 KB
writer.writeSync(chunk);
writer.writeSync(chunk);  // 16 KB total -- buffer full

// Start consuming so the buffer can actually drain
const consuming = text(readable);

// Buffer is full -- wait for drain
const canWrite = await ondrain(writer);
if (canWrite) {
  await writer.write('c');
}
await writer.end();
await consuming;
```

```cjs
const { push, ondrain, text } = require('node:stream/iter');

async function run() {
  const { writer, readable } = push({ budget: 16384 });
  const chunk = new Uint8Array(8192);  // 8 KB
  writer.writeSync(chunk);
  writer.writeSync(chunk);  // 16 KB total -- buffer full

  // Start consuming so the buffer can actually drain
  const consuming = text(readable);

  // Buffer is full -- wait for drain
  const canWrite = await ondrain(writer);
  if (canWrite) {
    await writer.write('c');
  }
  await writer.end();
  await consuming;
}

run().catch(console.error);
```

### `merge(...sources[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `...sources` {AsyncIterable|Iterable} whose chunks must be {Uint8Array\[]}
* `options` {Object}
  * `signal` {AbortSignal}
* Returns: {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}

Merge multiple async iterables by yielding batches in temporal order
(whichever source produces data first). All sources are consumed
concurrently, with at most one pending `next()` call per source.

If `signal` is already aborted when `merge()` is called, no source is
converted or read, so `merge()` does not throw for an invalid source: every
`next()` call on the returned iterable rejects with `signal.reason` until the
iterator's `return()` or `throw()` is called, as for [`pull()`][].

If a source fails, the returned iterable rejects with its error. `merge()`
calls `return()` on the other sources but does not wait for it to settle: an
async generator source that is suspended in an `await` only runs its cleanup
once that `await` completes.

If the iterator's `return()` is called while a `next()` call is pending, the
pending call fulfills with `{ done: true, value: undefined }` at once, and
`merge()` calls `return()` on the sources without waiting for it to settle.

The iterator's `throw(error)` waits until the `next()` calls made before it
have settled, as they would have, not with `error`. It then stops the merge
as a `return()` made at that time would, and rejects with `error`. Later
`next()` calls fulfill with `{ done: true, value: undefined }`. A `return()`
made while a `throw()` waits stops the merge at once, and the `throw()` then
rejects with its argument.

Calls to `next()` are settled in order. If `signal` aborts while `next()`
calls are pending, they all reject with `signal.reason`, as do later calls,
unless the merge had already finished.

```mjs
import { from, merge, text } from 'node:stream/iter';

const merged = merge(from('hello '), from('world'));
console.log(await text(merged)); // Order depends on timing
```

```cjs
const { from, merge, text } = require('node:stream/iter');

async function run() {
  const merged = merge(from('hello '), from('world'));
  console.log(await text(merged)); // Order depends on timing
}

run().catch(console.error);
```

### `tap(callback)`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `callback` {Function} `(chunks, options) => void` Called with each batch and
  with `null` when the source ends. `options.signal` is the pipeline's
  {AbortSignal}.
* Returns: {Function} A stateless transform.

Create a pass-through transform that observes batches without modifying them.
Useful for logging, metrics, or debugging.

```mjs
import { from, pull, text, tap } from 'node:stream/iter';

const result = pull(
  from('hello'),
  tap((chunks) => {
    if (chunks !== null) console.log('Batch size:', chunks.length);
  }),
);
console.log(await text(result));
```

```cjs
const { from, pull, text, tap } = require('node:stream/iter');

async function run() {
  const result = pull(
    from('hello'),
    tap((chunks) => {
      if (chunks !== null) console.log('Batch size:', chunks.length);
    }),
  );
  console.log(await text(result));
}

run().catch(console.error);
```

`tap()` intentionally does not prevent in-place modification of the
chunks by the tapping callback; but return values are ignored.

### `tapSync(callback)`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `callback` {Function}
* Returns: {Function}

Synchronous version of [`tap()`][].

## Multi-consumer

### `broadcast([options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `options` {Object}
  * `budget` {number} Buffer size in bytes. Must be a positive integer.
    **Default:** `65536`.
  * `backpressure` {string} `'strict'`, `'unbounded'`, `'drop-oldest'`, or
    `'drop-newest'`. **Default:** `'strict'`.
  * `signal` {AbortSignal}
* Returns: {Object}
  * `writer` {Writable}
  * `broadcast` {BroadcastChannel}

Create a push-model multi-consumer broadcast channel. A single writer pushes
data to multiple consumers. Each consumer has an independent cursor into a
shared buffer.

After `writer.fail()`, each consumer, including one added later, still reads
the data buffered for it, then rejects with the `fail()` reason.

`writer.end()` with no consumers completes at once if no write is pending;
consumers added later read the buffered data and then the end. If a write is
pending, the writer is closing instead: `end()` fulfills once no write is
pending and every consumer registered while the writer is closing, including
ones added after `end()` was called, has read past the end or detached. Until
a consumer is added, `end()` and the pending write stay pending.

Aborting `signal` fails the writer and then cancels the broadcast, both with
the abort reason: pending writes and a pending `writer.end()` reject with the
reason, as do later writes (`writeSync()` and `writevSync()` return `false`),
and every consumer rejects with the reason.

```mjs
import { broadcast, text } from 'node:stream/iter';

const { writer, broadcast: bc } = broadcast();

// Create consumers before writing
const c1 = bc.push();  // Consumer 1
const c2 = bc.push();  // Consumer 2

// Producer and consumers must run concurrently. Awaited writes
// block when the buffer fills until consumers read.
const producing = (async () => {
  await writer.write('hello');
  await writer.end();
})();

const [r1, r2] = await Promise.all([text(c1), text(c2)]);
console.log(r1); // 'hello'
console.log(r2); // 'hello'
await producing;
```

```cjs
const { broadcast, text } = require('node:stream/iter');

async function run() {
  const { writer, broadcast: bc } = broadcast();

  // Create consumers before writing
  const c1 = bc.push();  // Consumer 1
  const c2 = bc.push();  // Consumer 2

  // Producer and consumers must run concurrently. Awaited writes
  // block when the buffer fills until consumers read.
  const producing = (async () => {
    await writer.write('hello');
    await writer.end();
  })();

  const [r1, r2] = await Promise.all([text(c1), text(c2)]);
  console.log(r1); // 'hello'
  console.log(r2); // 'hello'
  await producing;
}

run().catch(console.error);
```

#### `broadcast.cancel([reason])`

* `reason` {any}

Cancel the broadcast. If `reason` is provided and is not `undefined`, all
consumers reject with that exact reason. A consumer with transforms is then
stopped as when its `signal` aborts: the transforms' `signal` aborts with
`reason`, the stateful transforms' iterators are closed, and its pending and
later reads reject with `reason`. If it is omitted or `undefined`,
consumers complete normally, as if their iterator's `return()` had been
called: a pending read fulfills with `{ done: true, value: undefined }`, and
no transform receives the flush signal (`null`).

Cancelling also closes the paired writer: afterwards its `canWrite` is `null`.
This lets a [`Broadcast.from()`][] pump stop pulling from its source. Writes
still pending are not written: they reject with `reason`, or if none is given
with an `ERR_INVALID_STATE` `TypeError`, the same object that
[`writer.signal`][]'s `reason` is. Later `write()`, `writev()`, and `end()`
calls reject with that same value, and `endSync()` returns `-1`, so
[`pipeTo()`][] and [`pipeToSync()`][] into the cancelled writer both report
it.

The buffered data is discarded. Consumers created with `broadcast.push()`
after cancelling are not registered and read none of the buffered data: their
first read rejects with `reason` if one was provided, or with the error
described below, and otherwise completes with `{ done: true }`.

If `writer.end()` had been called and the data written has not all been
delivered to every consumer, that data is discarded, and the promise that
`end()` returned rejects with the value that the pending writes reject with.
If all of it had been delivered, the promise fulfills with the number of
bytes written.

If the writer had already failed when `cancel()` is called without a reason
(including by `broadcast[Symbol.dispose]()`), the error is kept: the consumers
still read the data buffered for them, then reject with the `fail()` reason,
and consumers created later reject with it too. Such consumers stay counted in
`consumerCount` until they detach.

#### `broadcast.consumerCount`

* {number}

The number of active consumers.

#### `broadcast.push([...transforms][, options])`

* `...transforms` {Function|Object}
* `options` {Object}
  * `signal` {AbortSignal}
* Returns: {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}

Create a new consumer. Optional transforms are applied to this consumer's view
of the data.

Calling `return()` on the consumer's iterator detaches it at once, so it no
longer counts in `consumerCount` or for backpressure, even while a read is
pending: that read, and any read queued after it, fulfills with
`{ done: true, value: undefined }` at once. With transforms, the pipeline is
stopped as by [`pull()`][]'s `return()`: no transform receives the flush
signal (`null`).

Calling `throw(error)` on the consumer's iterator waits until the reads made
before it have settled: they get their data, the end, or their own error, as
they would have. It then stops the consumer as `return()` does, and rejects
with `error`. Later reads fulfill with `{ done: true, value: undefined }`.
With no read pending, `throw()` acts at once. A `return()` made while it
waits detaches the consumer at once, and the `throw()` then rejects with
`error`.

#### `broadcast[Symbol.dispose]()`

Alias for `broadcast.cancel()`.

### `Broadcast.from(input[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `input` {AsyncIterable|Iterable|BroadcastChannel}
* `options` {Object} Same as `broadcast()`.
* Returns: {BroadcastChannel|Object} A `broadcastProtocol` input returns its
  {BroadcastChannel} directly. Other inputs return `{ writer, broadcast }`.

Create a {BroadcastChannel} from an existing source. The source is consumed
automatically and pushed to all subscribers.

### `broadcastFrom(input[, options])`

<!-- YAML
added: v27.0.0-alpha.1.0.0
-->

* `input` {AsyncIterable|Iterable|BroadcastChannel|string|ArrayBuffer|ArrayBufferView|Object}
* `options` {Object} Same as `broadcast()`.
* Returns: {BroadcastChannel}

Create a {BroadcastChannel} fed from `input`, and return it. Unlike
[`Broadcast.from()`][], no writer is returned: the data comes from `input`.

If `input` implements `Symbol.for('Stream.broadcastProtocol')`, that method is
called with `options` and its result is returned; it must be an object.
Otherwise, `input` is normalized with [`from()`][] and written to a new
[`broadcast()`][] channel created with `options`. The source is read as the
consumers make room in the buffer. Cancelling the broadcast (including by
aborting `options.signal`) stops reading the source and closes it. If reading
the source fails, the consumers reject with the error.

`options` are converted before `input` is normalized. If `options.signal` is
already aborted, the returned broadcast is already cancelled with
`signal.reason`, and `input` is not normalized, so an invalid `input` does not
throw: every consumer rejects with `signal.reason`. The same applies to
[`Broadcast.from()`][], whose writer is then already failed.

```mjs
import { broadcastFrom, text } from 'node:stream/iter';

const bc = broadcastFrom(['hello', ' ', 'world']);
const [a, b] = await Promise.all([text(bc.push()), text(bc.push())]);
console.log(a); // 'hello world'
console.log(b); // 'hello world'
```

```cjs
const { broadcastFrom, text } = require('node:stream/iter');

async function run() {
  const bc = broadcastFrom(['hello', ' ', 'world']);
  const [a, b] = await Promise.all([text(bc.push()), text(bc.push())]);
  console.log(a); // 'hello world'
  console.log(b); // 'hello world'
}

run().catch(console.error);
```

### `share(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {AsyncIterable} The source to share.
* `options` {Object}
  * `budget` {number} Buffer size in bytes. Must be a positive integer.
    **Default:** `65536`.
  * `backpressure` {string} `'strict'`, `'unbounded'`, `'drop-oldest'`, or
    `'drop-newest'`. **Default:** `'strict'`.
  * `signal` {AbortSignal}
* Returns: {Share}

Create a pull-model multi-consumer shared stream. Unlike `broadcast()`, the
source is only read when a consumer pulls. Multiple consumers share a single
buffer.

If `source` implements `Symbol.for('Stream.shareProtocol')`, that method is
called with `options`, before they are validated, and its result is returned;
it must be an object.

Otherwise, `options` are converted before `source` is normalized. If
`options.signal` is already aborted, the returned share is already cancelled
with `signal.reason`, and `source` is not normalized, so an invalid `source`
does not throw: every consumer rejects with `signal.reason`.

A consumer created with `share.pull()` starts reading at the oldest entry still
in the buffer. Entries are released once every consumer has read them. When
every consumer has detached, the buffered data is kept for consumers that
attach later, and the source is not closed. Call `share.cancel()` (or dispose
the share) to release the source once it is no longer needed.

With `'strict'` backpressure, a consumer that needs to pull from the source
while the buffer is at or above `budget` is rejected with `ERR_OUT_OF_RANGE`
and detached; further reads from that consumer complete with `{ done: true }`.
Detaching keeps a consumer that is not retried (for example, one read with
`for await...of`, which does not call `return()` when a read rejects) from
holding buffered data and blocking the other consumers.

With `'unbounded'`, such a consumer waits until the slowest consumer releases
budget. With `'drop-newest'`, the entry pulled from the source is discarded
and the consumer then waits in the same way, so in both cases a stalled
consumer also stalls the consumers that are ahead of it. Only `'drop-oldest'`
lets consumers that are ahead continue, by discarding the oldest buffered
entries that the slowest consumer has not read yet. A batch pulled from the
source that is larger than `budget` is split into smaller entries first, so
eviction keeps the newest chunks that fit within the budget.

```mjs
import { from, share, text } from 'node:stream/iter';

const shared = share(from('hello'));

const c1 = shared.pull();
const c2 = shared.pull();

// Consume concurrently to avoid deadlock with small buffers.
const [r1, r2] = await Promise.all([text(c1), text(c2)]);
console.log(r1); // 'hello'
console.log(r2); // 'hello'
```

```cjs
const { from, share, text } = require('node:stream/iter');

async function run() {
  const shared = share(from('hello'));

  const c1 = shared.pull();
  const c2 = shared.pull();

  // Consume concurrently to avoid deadlock with small buffers.
  const [r1, r2] = await Promise.all([text(c1), text(c2)]);
  console.log(r1); // 'hello'
  console.log(r2); // 'hello'
}

run().catch(console.error);
```

### Class: `Share`

#### Static method: `Share.from(input[, options])`

<!-- YAML
added:
 - v25.9.0
-->

* `input` {AsyncIterable|Shareable}
* `options` {Object} Same as `share()`.
* Returns: {Share}

Create a {Share} from an existing source.

#### `share.cancel([reason])`

* `reason` {any}

Cancel the share. If `reason` is provided and is not `undefined`, all consumers
reject with that exact reason; a consumer with transforms is stopped as for
[`broadcast.cancel()`][]. If it is omitted or `undefined`, consumers complete
normally.

Consumers created with `share.pull()` after cancelling are not registered:
their first read rejects with `reason` if one was provided, or with the error
described below, and otherwise completes with `{ done: true }`.

If the source had already failed when `cancel()` is called without a reason
(including by `share[Symbol.dispose]()`), the error is kept: the consumers
still read the data buffered for them, then reject with the source's error,
and consumers created later reject with it too.

#### `share.consumerCount`

* {number}

The number of active consumers.

#### `share.pull([...transforms][, options])`

* `...transforms` {Function|Object}
* `options` {Object}
  * `signal` {AbortSignal}
* Returns: {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}

Create a new consumer of the shared source.

Calling `return()` on the consumer's iterator detaches it at once, so it no
longer counts in `consumerCount` or for backpressure, even while a read is
pending: that read, and any read queued after it, fulfills with
`{ done: true, value: undefined }` at once. With transforms, the pipeline is
stopped as by [`pull()`][]'s `return()`: no transform receives the flush
signal (`null`). If the read was waiting for the source, that read of the
source still completes: its result is buffered as any other, for the other
consumers and for consumers that attach later (unless the share has been
cancelled by then), and an error it reports is stored.

Calling `throw(error)` on the consumer's iterator waits until the reads made
before it have settled: they get their data, the end, or their own error, as
they would have. It then stops the consumer as `return()` does, and rejects
with `error`. Later reads fulfill with `{ done: true, value: undefined }`.
With no read pending, `throw()` acts at once. A `return()` made while it
waits detaches the consumer at once, and the `throw()` then rejects with
`error`.

#### `share[Symbol.dispose]()`

Alias for `share.cancel()`.

### Interface: `Shareable`

#### `sharable[Symbol.for('Stream.shareProtocol')]`

* {Function} that returns a {Share}.

### Interface: `SyncShareable`

#### `sharable[Symbol.for('Stream.shareSyncProtocol')]`

* {Function} that returns a {SyncShare}.

### `shareSync(source[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `source` {Iterable} The sync source to share.
* `options` {Object}
  * `budget` {number} Must be a positive integer.
    **Default:** `65536`.
  * `backpressure` {string} `'strict'` or `'drop-oldest'`.
    **Default:** `'strict'`.
* Returns: {SyncShare}

Synchronous version of [`share()`][]. If `source` implements
`Symbol.for('Stream.shareSyncProtocol')`, that method is called with `options`
and its result is returned; it must be an object.

A synchronous consumer cannot wait for the slowest consumer to release budget,
and the slowest consumer cannot advance while another consumer's read is
running. `'unbounded'` and `'drop-newest'` are therefore not supported and
throw `ERR_INVALID_ARG_VALUE`.

When the source throws, each consumer still reads the data buffered for it
first, and then throws the source's error.

### Class: `SyncShare`

#### Static method: `SyncShare.fromSync(input[, options])`

<!-- YAML
added:
 - v25.9.0
 - v24.20.0
-->

* `input` {Iterable|SyncShareable}
* `options` {Object}
* Returns: {SyncShare}

#### `share.cancel([reason])`

* `reason` {any}

Cancel the share. If `reason` is provided and is not `undefined`, all consumers
throw that exact reason. If it is omitted or `undefined`, consumers complete
normally.

Consumers created with `share.pull()` after cancelling are not registered:
their first read throws `reason` if one was provided, or the error described
below, and otherwise completes with `{ done: true }`.

If the source had already failed when `cancel()` is called without a reason
(including by `share[Symbol.dispose]()`), the error is kept: the consumers
still read the data buffered for them, then throw the source's error, and
consumers created later throw it too.

#### `share.consumerCount`

* {number}

The number of active consumers.

#### `share.pull([...transforms])`

* `...transforms` {Function|Object}
* Returns: {Iterable} whose chunks return {Uint8Array\[]}

Create a new consumer of the shared source.

Calling `return()` on the consumer's iterator detaches the consumer. Calling
`throw(error)` detaches it the same way, then throws `error`. Later reads
return `{ done: true, value: undefined }`.

#### `share[Symbol.dispose]()`

Alias for `share.cancel()`.

## Compression and decompression transforms

Compression and decompression transforms for use with `pull()`, `pullSync()`,
`pipeTo()`, and `pipeToSync()` are available via the [`node:zlib/iter`][]
module. See the [`node:zlib/iter` documentation][`node:zlib/iter`] for details.

## Classic stream interop

These utility functions bridge between classic
[`stream.Readable`][]/[`stream.Writable`][] streams and the `stream/iter`
API.

Both `fromReadable()` and `fromWritable()` accept duck-typed objects -- they
do not require the input to extend `stream.Readable` or `stream.Writable`
directly. The minimum contract is described below for each function.

### `fromReadable(readable)`

<!-- YAML
added:
 - v26.1.0
 - v24.20.0
-->

> Stability: 1 - Experimental

* `readable` {stream.Readable|Object} A classic Readable stream or a compatible
  object with `read()`, `pipe()`, `destroy()`, `on()`, and `removeListener()`
  methods.
* Returns: {AsyncIterable} whose chunks fulfill with {Uint8Array\[]}

Converts a classic Readable stream (or duck-typed equivalent) into a
stream/iter async iterable source that can be passed to [`from()`][],
[`pull()`][], [`text()`][], etc.

If the object implements the [`toAsyncStreamable`][] protocol (as
`stream.Readable` does), that protocol is used. Otherwise, the function
duck-types on `read()`, `pipe()`, `destroy()`, `on()`, and `removeListener()`
(EventEmitter) and wraps the stream with a batched async iterator.

The result is cached per instance -- calling `fromReadable()` twice with the
same stream returns the same iterable.

For object-mode or encoded Readable streams, chunks are automatically
normalized to `Uint8Array`.

```mjs
import { Readable } from 'node:stream';
import { fromReadable, text } from 'node:stream/iter';

const readable = new Readable({
  read() { this.push('hello world'); this.push(null); },
});

const result = await text(fromReadable(readable));
console.log(result); // 'hello world'
```

```cjs
const { Readable } = require('node:stream');
const { fromReadable, text } = require('node:stream/iter');

const readable = new Readable({
  read() { this.push('hello world'); this.push(null); },
});

async function run() {
  const result = await text(fromReadable(readable));
  console.log(result); // 'hello world'
}
run();
```

### `fromWritable(writable[, options])`

<!-- YAML
added:
 - v26.1.0
 - v24.20.0
-->

> Stability: 1 - Experimental

* `writable` {stream.Writable|Object} A classic Writable stream or a compatible
  object with `write()`, `end()`, `destroy()`, `on()`, and `removeListener()`
  methods.
* `options` {Object}
  * `backpressure` {string} Backpressure policy. **Default:** `'strict'`.
    * `'strict'` -- one write may wait while the buffer is full. Further writes
      are rejected until it is accepted or canceled.
    * `'unbounded'` -- writes are queued while the buffer is full. Recommended
      for use with [`pipeTo()`][].
    * `'drop-newest'` -- writes are silently discarded when the buffer is full.
    * `'drop-oldest'` -- **not supported**. Throws `ERR_INVALID_ARG_VALUE`.
* Returns: {Object} A stream/iter Writer adapter.

Creates a stream/iter Writer adapter from a classic Writable stream (or
duck-typed equivalent). The adapter can be passed to [`pipeTo()`][] as a
destination.

Since all writes on a classic Writable are fundamentally asynchronous,
the synchronous Writer methods (`writeSync`, `writevSync`, `endSync`) always
return `false` or `-1`, deferring to the async path. A queued `write()` or
`writev()` can be canceled with its `options.signal` before it reaches the
classic Writable.

If `writer.fail(reason)` receives a non-Error reason, the classic Writable is
destroyed with an `ERR_FALSY_VALUE_REJECTION` or `ERR_OPERATION_FAILED` error.
Its `reason` property contains the original value, which remains the Writer's
stored failure reason.

The result is cached per instance and backpressure policy -- calling
`fromWritable()` twice with the same stream and `backpressure` option returns
the same Writer.

For duck-typed streams that do not expose `writableHighWaterMark`,
`writableLength`, or similar properties, sensible defaults are used.
Object-mode writables (if detectable) are rejected since the Writer
interface is bytes-only.

```mjs
import { Writable } from 'node:stream';
import { from, fromWritable, pipeTo } from 'node:stream/iter';

const writable = new Writable({
  write(chunk, encoding, cb) { console.log(chunk.toString()); cb(); },
});

await pipeTo(from('hello world'),
             fromWritable(writable, { backpressure: 'unbounded' }));
```

```cjs
const { Writable } = require('node:stream');
const { from, fromWritable, pipeTo } = require('node:stream/iter');

async function run() {
  const writable = new Writable({
    write(chunk, encoding, cb) { console.log(chunk.toString()); cb(); },
  });

  await pipeTo(from('hello world'),
               fromWritable(writable, { backpressure: 'unbounded' }));
}
run();
```

### `toReadable(source[, options])`

<!-- YAML
added:
 - v26.1.0
 - v24.20.0
-->

> Stability: 1 - Experimental

* `source` {AsyncIterable} whose chunks must fulfill with {Uint8Array\[]}
  the return value of [`pull()`][] or [`from()`][].
* `options` {Object}
  * `highWaterMark` {number} The internal buffer size in bytes before
    backpressure is applied. **Default:** `65536` (64 KB).
  * `signal` {AbortSignal} An optional signal to abort the readable.
* Returns: {stream.Readable}

Creates a byte-mode [`stream.Readable`][] from the `source`
(the native batch format used by the stream/iter API). Each `Uint8Array` in a
yielded batch is pushed as a separate chunk into the Readable.

Classic streams cannot represent arbitrary values as emitted errors. A
non-Error reason is wrapped in an `ERR_FALSY_VALUE_REJECTION` or
`ERR_OPERATION_FAILED` error whose `reason` property contains the original
value.

```mjs
import { createWriteStream } from 'node:fs';
import { from, pull, toReadable } from 'node:stream/iter';
import { compressGzip } from 'node:zlib/iter';

const source = pull(from('hello world'), compressGzip());
const readable = toReadable(source);

readable.pipe(createWriteStream('output.gz'));
```

```cjs
const { createWriteStream } = require('node:fs');
const { from, pull, toReadable } = require('node:stream/iter');
const { compressGzip } = require('node:zlib/iter');

const source = pull(from('hello world'), compressGzip());
const readable = toReadable(source);

readable.pipe(createWriteStream('output.gz'));
```

### `toReadableSync(source[, options])`

<!-- YAML
added:
 - v26.1.0
 - v24.20.0
-->

> Stability: 1 - Experimental

* `source` {Iterable} whose chunks must return {Uint8Array\[]}, such as the
  return value of [`pullSync()`][] or [`fromSync()`][].
* `options` {Object}
  * `highWaterMark` {number} The internal buffer size in bytes before
    backpressure is applied. **Default:** `65536` (64 KB).
* Returns: {stream.Readable}

Creates a byte-mode [`stream.Readable`][] from the `source`.
The `_read()` method pulls from the iterator
synchronously, so data is available immediately via `readable.read()`.

```mjs
import { fromSync, toReadableSync } from 'node:stream/iter';

const source = fromSync('hello world');
const readable = toReadableSync(source);

console.log(readable.read().toString()); // 'hello world'
```

```cjs
const { fromSync, toReadableSync } = require('node:stream/iter');

const source = fromSync('hello world');
const readable = toReadableSync(source);

console.log(readable.read().toString()); // 'hello world'
```

### `toWritable(writer)`

<!-- YAML
added:
 - v26.1.0
 - v24.20.0
-->

> Stability: 1 - Experimental

* `writer` {Object} A stream/iter Writer. Only the `write()` method is
  required; `end()`, `fail()`, `writeSync()`, `writevSync()`, `endSync()`,
  and `writev()` are optional.
* Returns: {stream.Writable}

Creates a classic [`stream.Writable`][] backed by a stream/iter Writer.

Each `_write()` / `_writev()` call attempts the Writer's synchronous method
first (`writeSync` / `writevSync`), falling back to the async method if the
sync path returns `false`. Similarly, `_final()` tries `endSync()`
before `end()`. When the sync path succeeds, the callback is deferred via
`queueMicrotask` to preserve the async resolution contract.

Classic stream callbacks cannot represent arbitrary values as errors. A
non-Error reason is wrapped in an `ERR_FALSY_VALUE_REJECTION` or
`ERR_OPERATION_FAILED` error before it is passed to the callback. The error's
`reason` property contains the original value.

Destroying the Writable before successful completion calls `writer.fail()`.
If `fail()` is unavailable, `Symbol.dispose` or `Symbol.asyncDispose` is used
when implemented by the Writer.

The Writable uses the default classic stream `highWaterMark`. Classic stream
backpressure bounds writes waiting to reach the underlying Writer, while the
Writer controls completion of the active `_write()` or `_writev()` operation.

```mjs
import { push, toWritable } from 'node:stream/iter';

const { writer, readable } = push();
const writable = toWritable(writer);

writable.write('hello');
writable.end();
```

```cjs
const { push, toWritable } = require('node:stream/iter');

const { writer, readable } = push();
const writable = toWritable(writer);

writable.write('hello');
writable.end();
```

## Protocol symbols

These well-known symbols allow third-party objects to participate in the
streaming protocol without importing from `node:stream/iter` directly.

### `Stream.broadcastProtocol`

* Value: `Symbol.for('Stream.broadcastProtocol')`

The value must be a function. When called by `Broadcast.from()`, it receives
the options passed to `Broadcast.from()` and must return an object conforming
to the {BroadcastChannel} interface. The implementation is fully custom -- it can
manage consumers, buffering, and backpressure however it wants.

```mjs
import {
  broadcast as createBroadcast,
  Broadcast,
  text,
} from 'node:stream/iter';

// This example defers to the built-in Broadcast, but a custom
// implementation could use any mechanism.
class MessageBus {
  #broadcast;
  #writer;

  constructor() {
    const { writer, broadcast } = createBroadcast();
    this.#writer = writer;
    this.#broadcast = broadcast;
  }

  [Symbol.for('Stream.broadcastProtocol')](options) {
    return this.#broadcast;
  }

  send(data) {
    this.#writer.write(new TextEncoder().encode(data));
  }

  close() {
    this.#writer.end();
  }
}

const bus = new MessageBus();
const broadcast = Broadcast.from(bus);
const consumer = broadcast.push();
bus.send('hello');
bus.close();
console.log(await text(consumer)); // 'hello'
```

```cjs
const {
  broadcast: createBroadcast,
  Broadcast,
  text,
} = require('node:stream/iter');

// This example defers to the built-in Broadcast, but a custom
// implementation could use any mechanism.
class MessageBus {
  #broadcast;
  #writer;

  constructor() {
    const { writer, broadcast } = createBroadcast();
    this.#writer = writer;
    this.#broadcast = broadcast;
  }

  [Symbol.for('Stream.broadcastProtocol')](options) {
    return this.#broadcast;
  }

  send(data) {
    this.#writer.write(new TextEncoder().encode(data));
  }

  close() {
    this.#writer.end();
  }
}

const bus = new MessageBus();
const broadcast = Broadcast.from(bus);
const consumer = broadcast.push();
bus.send('hello');
bus.close();
text(consumer).then(console.log); // 'hello'
```

### `Stream.drainableProtocol`

* Value: `Symbol.for('Stream.drainableProtocol')`

Implement to make a writer compatible with `ondrain()`. The method should
return `null` if no backpressure, or a promise that fulfills with a truthy value
when backpressure clears.

```mjs
import { ondrain } from 'node:stream/iter';

class CustomWriter {
  #queue = [];
  #drain = null;
  #closed = false;
  [Symbol.for('Stream.drainableProtocol')]() {
    if (this.#closed) return null;
    if (this.#queue.length < 3) return Promise.resolve(true);
    this.#drain ??= Promise.withResolvers();
    return this.#drain.promise;
  }
  write(chunk) {
    this.#queue.push(chunk);
  }
  flush() {
    this.#queue.length = 0;
    this.#drain?.resolve(true);
    this.#drain = null;
  }
  close() {
    this.#closed = true;
  }
}
const writer = new CustomWriter();
const ready = ondrain(writer);
console.log(ready); // Promise { true } -- no backpressure
```

```cjs
const { ondrain } = require('node:stream/iter');

class CustomWriter {
  #queue = [];
  #drain = null;
  #closed = false;

  [Symbol.for('Stream.drainableProtocol')]() {
    if (this.#closed) return null;
    if (this.#queue.length < 3) return Promise.resolve(true);
    this.#drain ??= Promise.withResolvers();
    return this.#drain.promise;
  }

  write(chunk) {
    this.#queue.push(chunk);
  }

  flush() {
    this.#queue.length = 0;
    this.#drain?.resolve(true);
    this.#drain = null;
  }

  close() {
    this.#closed = true;
  }
}

const writer = new CustomWriter();
const ready = ondrain(writer);
console.log(ready); // Promise { true } -- no backpressure
```

### `Stream.shareProtocol`

* Value: `Symbol.for('Stream.shareProtocol')`

The value must be a function. When called by `Share.from()`, it receives the
options passed to `Share.from()` and must return an object conforming to the
{Share} interface. The implementation is fully custom -- it can manage the shared
source, consumers, buffering, and backpressure however it wants.

```mjs
import { share, Share, text } from 'node:stream/iter';

// This example defers to the built-in share(), but a custom
// implementation could use any mechanism.
class DataPool {
  #share;

  constructor(source) {
    this.#share = share(source);
  }

  [Symbol.for('Stream.shareProtocol')](options) {
    return this.#share;
  }
}

const pool = new DataPool(
  (async function* () {
    yield 'hello';
  })(),
);

const shared = Share.from(pool);
const consumer = shared.pull();
console.log(await text(consumer)); // 'hello'
```

```cjs
const { share, Share, text } = require('node:stream/iter');

// This example defers to the built-in share(), but a custom
// implementation could use any mechanism.
class DataPool {
  #share;

  constructor(source) {
    this.#share = share(source);
  }

  [Symbol.for('Stream.shareProtocol')](options) {
    return this.#share;
  }
}

const pool = new DataPool(
  (async function* () {
    yield 'hello';
  })(),
);

const shared = Share.from(pool);
const consumer = shared.pull();
text(consumer).then(console.log); // 'hello'
```

### `Stream.shareSyncProtocol`

* Value: `Symbol.for('Stream.shareSyncProtocol')`

The value must be a function. When called by `SyncShare.fromSync()`, it receives
the options passed to `SyncShare.fromSync()` and must return an object conforming
to the {SyncShare} interface. The implementation is fully custom -- it can manage
the shared source, consumers, and buffering however it wants.

```mjs
import { shareSync, SyncShare, textSync } from 'node:stream/iter';

// This example defers to the built-in shareSync(), but a custom
// implementation could use any mechanism.
class SyncDataPool {
  #share;

  constructor(source) {
    this.#share = shareSync(source);
  }

  [Symbol.for('Stream.shareSyncProtocol')](options) {
    return this.#share;
  }
}

const encoder = new TextEncoder();
const pool = new SyncDataPool(
  function* () {
    yield [encoder.encode('hello')];
  }(),
);

const shared = SyncShare.fromSync(pool);
const consumer = shared.pull();
console.log(textSync(consumer)); // 'hello'
```

```cjs
const { shareSync, SyncShare, textSync } = require('node:stream/iter');

// This example defers to the built-in shareSync(), but a custom
// implementation could use any mechanism.
class SyncDataPool {
  #share;

  constructor(source) {
    this.#share = shareSync(source);
  }

  [Symbol.for('Stream.shareSyncProtocol')](options) {
    return this.#share;
  }
}

const encoder = new TextEncoder();
const pool = new SyncDataPool(
  function* () {
    yield [encoder.encode('hello')];
  }(),
);

const shared = SyncShare.fromSync(pool);
const consumer = shared.pull();
console.log(textSync(consumer)); // 'hello'
```

### `Stream.toAsyncStreamable`

* Value: `Symbol.for('Stream.toAsyncStreamable')`

The value must be a function that converts the object into a streamable value.
When the object is passed to `from()`, this method is called to produce the
actual data. It may return any value that resolves to a string, `Uint8Array`,
`AsyncIterable`, `Iterable`, or another streamable object.

```mjs
import { from, text } from 'node:stream/iter';

class Greeting {
  #name;

  constructor(name) {
    this.#name = name;
  }

  [Symbol.for('Stream.toAsyncStreamable')]() {
    return `hello ${this.#name}`;
  }
}

const stream = from(new Greeting('world'));
console.log(await text(stream)); // 'hello world'
```

```cjs
const { from, text } = require('node:stream/iter');

class Greeting {
  #name;

  constructor(name) {
    this.#name = name;
  }

  [Symbol.for('Stream.toAsyncStreamable')]() {
    return `hello ${this.#name}`;
  }
}

const stream = from(new Greeting('world'));
text(stream).then(console.log); // 'hello world'
```

### `Stream.toStreamable`

* Value: `Symbol.for('Stream.toStreamable')`

The value must be a function that synchronously converts the object into a
streamable value. When the object is passed to `fromSync()`, this method is
called to produce the actual data. It must synchronously return a streamable
value: a string, `Uint8Array`, or `Iterable`. It must not return a promise:
[`from()`][] rejects a promise returned by this method with a `TypeError`,
including for a nested value or the output of a transform. Use
`Stream.toAsyncStreamable` to convert an object asynchronously.

```mjs
import { fromSync, textSync } from 'node:stream/iter';

class Greeting {
  #name;

  constructor(name) {
    this.#name = name;
  }

  [Symbol.for('Stream.toStreamable')]() {
    return `hello ${this.#name}`;
  }
}

const stream = fromSync(new Greeting('world'));
console.log(textSync(stream)); // 'hello world'
```

```cjs
const { fromSync, textSync } = require('node:stream/iter');

class Greeting {
  #name;

  constructor(name) {
    this.#name = name;
  }

  [Symbol.for('Stream.toStreamable')]() {
    return `hello ${this.#name}`;
  }
}

const stream = fromSync(new Greeting('world'));
console.log(textSync(stream)); // 'hello world'
```

[Byte streams]: #byte-streams
[Iterable Streams API]: https://iter-streams.proposal.wintertc.org/
[`--experimental-stream-iter`]: cli.md#--experimental-stream-iter
[`Broadcast.from()`]: #broadcastfrominput-options
[`Buffer.from()`]: buffer.md#static-method-bufferfromstring-encoding
[`Share.from()`]: #static-method-sharefrominput-options
[`SyncShare.fromSync()`]: #static-method-syncsharefromsyncinput-options
[`array()`]: #arraysource-options
[`arrayBuffer()`]: #arraybuffersource-options
[`broadcast()`]: #broadcastoptions
[`broadcast.cancel()`]: #broadcastcancelreason
[`broadcast.push()`]: #broadcastpushtransforms-options
[`bytes()`]: #bytessource-options
[`channel.abort()`]: #channelabortreason
[`dump()`]: #drainsource-options
[`duplex()`]: #duplexoptions
[`filehandle.writer()`]: fs.md#filehandlewriteroptions
[`from()`]: #frominput
[`fromReadable()`]: #fromreadablereadable
[`fromSync()`]: #fromsyncinput
[`fromWritable()`]: #fromwritablewritable-options
[`node:zlib/iter`]: zlib.md#iterable-compression
[`ondrain()`]: #ondraindrainable
[`pipeTo()`]: #pipetosource-transforms-writer-options
[`pipeToSync()`]: #pipetosyncsource-transforms-writer-options
[`pull()`]: #pullsource-transforms-options
[`pullSync()`]: #pullsyncsource-transforms
[`push()`]: #pushtransforms-options
[`share()`]: #sharesource-options
[`share.pull()`]: #sharepulltransforms-options
[`stream.Readable`]: stream.md#class-streamreadable
[`stream.Writable`]: stream.md#class-streamwritable
[`stream.writer`]: quic.md#streamwriter
[`tap()`]: #tapcallback
[`text()`]: #textsource-options
[`toAsyncStreamable`]: #streamtoasyncstreamable
[`toReadable()`]: #toreadablesource-options
[`toReadableSync()`]: #toreadablesyncsource-options
[`toWritable()`]: #towritablewriter
[`writer.end()`]: #writerendoptions
[`writer.signal`]: #writersignal
