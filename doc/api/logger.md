# Logger

<!--introduced_in=REPLACEME-->

> Stability: 1.0 - Early development

<!-- source_link=lib/logger.js -->

The `node:logger` module provides a structured logging facade. A logger
composes log events and passes them to a provider. Providers control filtering,
encoding, buffering, and output. Libraries can log through a logger without
deciding where their logs go, and applications choose the provider.

This module is only available under the `node:` scheme, and only when the
[`--experimental-logger`][] flag is enabled.

```mjs
import create from 'node:logger';

const logger = create({ name: 'example' });
logger.info('server started', { port: 3000 });
```

```cjs
const create = require('node:logger');

const logger = create({ name: 'example' });
logger.info('server started', { port: 3000 });
```

The module exports the [`logger.create()`][] function, with the other exports
as properties of it. ES modules can also import each export by name.

The implementation is shared with the [`@nodejs/logger`][] package, and the
two interoperate: see [`logger.getDefaultProvider()`][].

## Log events

Providers receive a log event with the following properties:

* `timestamp` {number} Milliseconds since the Unix epoch.
* `level` {Object}
  * `name` {string} The level name.
  * `value` {number} The numeric level value. Larger values are more severe.
* `name` {string|undefined} The logger name.
* `message` {any} The log message value.
* `bindings` {Object} Attributes associated with the logger and its parents.
* `attributes` {Object} Attributes supplied for this event.

A new event object is created for each log call and is not frozen. The
`attributes` object is a shallow copy of the attributes supplied for the event
and is not frozen. Built-in levels and the logger's bindings are shared between
events and are shallowly frozen. When a direct value of the bindings is a
function, `bindings` is instead a new, unfrozen copy. The message value is
retained as provided and is not cloned or frozen. Nested values are not cloned
or frozen. Providers should treat the entire event as read-only, since an
[`AggregateProvider`][] passes the same event to each of its providers, and
must copy nested values before retaining or modifying them asynchronously.

If a direct value of `bindings` or `attributes` is a function, the logger invokes
it for every event and replaces it in the event with the returned value. Nested
functions are not invoked.

## `logger.getDefaultProvider()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Object}
  * `log` {Function}
    * `event` {Object}
    * `context` {Object}
    * Returns: {void} The return value is ignored.
  * `isEnabled` {Function|undefined}
    * `level` {Object}
    * `context` {Object}
    * Returns: {any} Only `false` disables the event.

Returns the provider used when a logger is created without an explicit provider.
Until set, the first call or logger creation lazily creates a
[`ConsoleProvider`][]. The same default provider is reused by subsequent loggers.

The default provider is process-wide. `node:logger` and every copy of the
[`@nodejs/logger`][] package loaded in the process share the same default
provider, so that libraries can create loggers without an explicit provider
and still log to the provider configured by the application, whichever of them
it used. `instanceof` checks against provider classes from another copy fail.

## `logger.setDefaultProvider(provider)`

<!-- YAML
added: REPLACEME
-->

* `provider` {Object} The provider to use by default.
* Returns: {undefined}

Sets the provider used when a logger is created without an explicit provider.
Existing loggers retain their provider.

```cjs
const create = require('node:logger');

create.setDefaultProvider(new create.EventProvider());
const logger = create();
```

When `provider` differs from the current default, the process emits the
[`'defaultLoggerProviderChanged'`][] event with `provider` and the current
default provider. This event allows an application to detect when a dependency
changes the default provider. If the application does not wish to allow the
default provider to be changed, it can throw an error synchronously which will
be propagated up to the code that called `setDefaultProvider()`.

Calling `setDefaultProvider()` from a `'defaultLoggerProviderChanged'` listener
throws an `ERR_INVALID_STATE` error.

### Event: `'defaultLoggerProviderChanged'`

<!-- YAML
added: REPLACEME
-->

* `provider` {Object} The new default logger provider.
* `defaultProvider` {Object|undefined} The default logger provider at the time
  the event is emitted.

Emitted on `process`, synchronously, when [`logger.setDefaultProvider()`][] is
called with a provider that differs from the current default provider.

```cjs
process.on('defaultLoggerProviderChanged', (provider, defaultProvider) => {
  throw new Error('The default logger provider is managed by the application');
});
```

## `logger.create([provider][, options])`

<!-- YAML
added: REPLACEME
-->

* `provider` {Object} The provider that receives log events. **Default:**
  The value returned by [`logger.getDefaultProvider()`][].
* `options` {Object}
  * `name` {string} The logger name.
  * `bindings` {Object} Attributes included in every event from the logger.
    **Default:** `{}`.
* Returns: {Logger}

Creates a logger. If the first argument does not implement the provider
contract, it is treated as `options`.

```cjs
const { create, EventProvider } = require('node:logger');

const defaultLogger = create();

const provider = new EventProvider();
provider.on('log', (event) => {
  // Handle the structured event.
});
const eventLogger = create(provider, {
  name: 'api',
  bindings: { service: 'users' },
});
```

## Provider contract

A provider is an object with a synchronous `log(event, context)` method. It may also
implement `isEnabled(level, context)` to prevent events from being composed:

```cjs
class CustomProvider {
  isEnabled(level, context) {
    return level.value >= 30;
  }

  log(event, context) {
    // Handle the structured event.
  }
}
```

The `level` passed to `isEnabled()` is a level descriptor, which is frozen for
built-in levels. The same `context` object is passed to both methods for every
event from a logger and contains the logger's `name` and `bindings`. Providers
should not modify it. Only an exact `false` return value disables the event. A
provider without `isEnabled()` receives every event.

Provider methods run synchronously in the logging call. Exceptions propagate to
the caller. A provider that performs asynchronous work must enqueue or copy the
event synchronously. A provider that serializes the `message` must either do so
synchronously or do so on a copy of the `message` that was created
synchronously.

## Class: `Logger`

<!-- YAML
added: REPLACEME
-->

### `new Logger([provider][, options])`

<!-- YAML
added: REPLACEME
-->

* `provider` {Object} The provider that receives log events. **Default:**
  The value returned by [`logger.getDefaultProvider()`][].
* `options` {Object}
  * `name` {string} The logger name.
  * `bindings` {Object} Attributes included in every event from the logger.

Equivalent to [`logger.create()`][].

### `logger.provider`

<!-- YAML
added: REPLACEME
-->

* {Object}

The provider used by the logger. The property is read-only.

### `logger.name`

<!-- YAML
added: REPLACEME
-->

* {string|undefined}

The logger name.

### `logger.bindings`

<!-- YAML
added: REPLACEME
-->

* {Object}

The shallowly frozen bindings associated with the logger.

### `logger.trace(message[, attributes])`

### `logger.debug(message[, attributes])`

### `logger.info(message[, attributes])`

### `logger.warn(message[, attributes])`

### `logger.error(message[, attributes])`

### `logger.fatal(message[, attributes])`

<!-- YAML
added: REPLACEME
-->

* `message` {any} The log message value.
* `attributes` {Object} Attributes associated with this event. **Default:** `{}`.
* Returns: {undefined}

Creates a structured event at the corresponding level and passes it to the
provider if the provider enables that level.

When the provider is a [`ConsoleProvider`][], an [`EventProvider`][], or an
[`AggregateProvider`][] made up only of those providers and providers without
`isEnabled()`, these methods are resolved when the logger is created and again
whenever a provider's `level` changes. Methods for disabled levels are then a
shared no-op function, so calling them does not consult the provider. The
JavaScript engine can usually optimize such calls away entirely. Because of
this, methods for disabled levels do not validate their receiver or arguments.
For other providers, including providers that override `isEnabled()`, each call
checks `isEnabled()`.

```cjs
const { ConsoleProvider, create } = require('node:logger');

const provider = new ConsoleProvider({ level: 'info' });
const logger = create(provider);
logger.debug('not logged'); // No-op.
provider.level = 'debug';
logger.debug('logged');
```

```cjs
logger.info('request completed', {
  method: 'GET',
  statusCode: 200,
});
```

### `logger.log(level, message[, attributes])`

<!-- YAML
added: REPLACEME
-->

* `level` {string|Object} A built-in level name or an object containing a
  `name` {string} and integer `value` {number}.
* `message` {any} The log message value.
* `attributes` {Object} Attributes associated with this event. **Default:** `{}`.
* Returns: {undefined}

Creates an event at a built-in or custom level.

```cjs
logger.log({ name: 'notice', value: 35 }, 'configuration reloaded');
```

### `logger.isEnabled(level)`

<!-- YAML
added: REPLACEME
-->

* `level` {string|Object} A built-in level name or custom level descriptor.
* Returns: {boolean}

Returns whether the provider enables the level for this logger.

### `logger.child(bindings[, options])`

<!-- YAML
added: REPLACEME
-->

* `bindings` {Object} Additional logger bindings.
* `options` {Object}
  * `name` {string} A name for the child. **Default:** The parent logger's name.
* Returns: {Logger}

Creates a logger that uses the same provider and adds to the parent's bindings.
Child bindings with the same key replace parent bindings.

## Class: `AggregateProvider`

<!-- YAML
added: REPLACEME
-->

The `AggregateProvider` delivers log events to a fixed list of providers. It
enables an event when at least one provider enables it. Each provider's
`isEnabled()` method is checked again immediately before delivery, and a
provider that returns `false` does not receive the event. Providers are called
in list order. Exceptions propagate immediately and prevent later providers
from being called.

### `new AggregateProvider(providers)`

<!-- YAML
added: REPLACEME
-->

* `providers` {Object\[]} The providers that receive log events.

The array may be empty. The providers are copied and validated during
construction. Duplicate and nested aggregate providers are supported.

### `aggregateProvider.providers`

<!-- YAML
added: REPLACEME
-->

* {Object\[]}

The frozen provider list. The provider objects themselves are not frozen.

## Class: `ConsoleProvider`

<!-- YAML
added: REPLACEME
-->

The `ConsoleProvider` serializes each event and writes it followed by a newline
to stdout or stderr. Events are serialized as JSON by default.

### `new ConsoleProvider([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `destination` {string} Either `'stdout'` or `'stderr'`. **Default:**
    `'stdout'`.
  * `flatten` {boolean} Whether to copy bindings and attributes into the
    top-level serialized record. **Default:** `false`.
  * `level` {string|Object} The minimum enabled level. **Default:** `'info'`.
  * `maxLength` {number} The maximum number of characters to buffer. Records
    are written before the buffer would exceed it, and a record longer than
    `maxLength` by itself is dropped. **Default:** `0`, for no limit.
  * `minLength` {number} When greater than `0`, records are buffered until at
    least this many characters are, and are not written at the end of each
    turn of the event loop. Must be less than 1 MiB. **Default:** `0`.
  * `periodicFlush` {number} The interval in milliseconds at which buffered
    records are written. Useful with `minLength`. **Default:** `0`, for no
    periodic flush.
  * `pid` {boolean} Whether to add the process ID as a top-level `pid` property
    to serialized records. **Default:** `false`.
  * `serializer` {Function} A function that receives a log record and returns
    a string. **Default:** A JSON serializer.
  * `sync` {boolean} Whether each record is written as soon as it is logged.
    **Default:** `false`.

When `flatten` is `true`, bindings are copied into the top-level record first,
followed by attributes. Attributes therefore replace bindings with the same
property name. The level descriptor is emitted as a numeric `level` property and
a string `levelName` property. The `level`, `levelName`, `message`, `name`, and
`timestamp` event properties, along with `pid` when enabled, take precedence
over both. The original `bindings` and `attributes` containers are not included
in the record.

The default serializer follows [`JSON.stringify()`][] semantics, including
calling `toJSON()` methods, with these additions:

* `BigInt` values are serialized as decimal strings.
* `Error` objects include their `name`, `message`, and `stack`, along with
  `code`, `cause`, `errors`, and enumerable properties when present.
* Circular references are serialized as the string `'[Circular]'`.

Values that [`JSON.stringify()`][] normally omits, such as `undefined`,
functions, and symbols used as object properties, are still omitted.

[`util.inspect()`][] can be used when JavaScript-style diagnostic output is
preferred over JSON:

```cjs
const { ConsoleProvider, create } = require('node:logger');
const { inspect } = require('node:util');

const logger = create(new ConsoleProvider({ serializer: inspect }));
logger.info('started', { processId: 1n });
```

### Writing records

Records are buffered, then written synchronously, in a single batch:

* By default, at the end of the current turn of the event loop, or as soon as
  32 KiB of records are buffered.
* With `sync`, as soon as each record is logged.
* With `minLength`, once that many characters are buffered, or on
  `periodicFlush`.
* When [`consoleProvider.flush()`][] or [`consoleProvider.flushSync()`][] is
  called.
* When the process or worker thread exits, including through
  `process.exit()`. Records logged from `'exit'` listeners are written
  immediately.

Since writes are synchronous, they block the thread while the destination is
not accepting data, for example while a pipe is full because its reader is
slow. Records are never written from another thread, and are never dropped
because the destination is slow.

Records still buffered when a worker is stopped with [`worker.terminate()`][]
are lost.

#### Worker threads

Each thread has its own default provider, and its own `ConsoleProvider`
instances. Records written by different threads never interleave, whatever
their size and whatever stdout or stderr refers to. Without coordination, the
operating system only guarantees that small writes to pipes are not interleaved
(up to 4096 bytes on Linux and 512 bytes on macOS), and records split across
writes can be corrupted.

When `node:logger` is loaded in the main thread, it creates a lock shared
with every worker created afterwards, including nested workers. Each thread
takes it while writing a batch to stdout or stderr directly. **For the best
performance, load `node:logger` in the main thread before creating
workers**, even if the main thread does not log:

```cjs
require('node:logger');
const { Worker } = require('node:worker_threads');

new Worker('./worker.js');
```

Workers created before that, and the workers they create, write their batches
through their own `process.stdout` and `process.stderr` instead, which Node.js
forwards to the main thread. This is slower, the batches are written
asynchronously even with `sync`, and records still being forwarded when a
worker is stopped with [`worker.terminate()`][] are lost. In the main thread,
batches are queued after any data pending in `process.stdout` or
`process.stderr`, such as forwarded output or `console.log()` output, rather
than written directly.

The lock covers both stdout and stderr, and is shared with every copy of the
[`@nodejs/logger`][] package that uses the same lock version. Other writers
that use the file descriptors directly from other threads are not coordinated. If a thread stops
while holding the lock, for example because of [`worker.terminate()`][], other
threads take it over after 2 seconds.

### `consoleProvider.destination`

<!-- YAML
added: REPLACEME
-->

* {string}

The configured destination.

### `consoleProvider.flatten`

<!-- YAML
added: REPLACEME
-->

* {boolean}

Whether bindings and attributes are flattened into the serialized record.

### `consoleProvider.level`

<!-- YAML
added: REPLACEME
-->

* {Object}

The minimum level descriptor. Set this property to a built-in level name or a
custom level descriptor to update the minimum level.

### `consoleProvider.pid`

<!-- YAML
added: REPLACEME
-->

* {boolean}

Whether serialized records include the process ID.

### `consoleProvider.serializer`

<!-- YAML
added: REPLACEME
-->

* {Function}

The configured serializer.

### `consoleProvider.stream`

<!-- YAML
added: REPLACEME
-->

* {fs.Utf8Stream}

The underlying [`fs.Utf8Stream`][], used in synchronous mode. Its `'drop'`
event reports records dropped because of `maxLength`, and its `'error'` event
reports write errors, synchronously with `sync` and asynchronously otherwise.
Records that could not be written are discarded. Writing to the stream
directly bypasses the provider's batching and stdio lock.

### `consoleProvider.flush([callback])`

<!-- YAML
added: REPLACEME
-->

* `callback` {Function} Called with `null`, or the write error, once buffered
  records are written.
* Returns: {undefined}

Writes buffered records synchronously, then calls `callback` asynchronously.
Without `callback`, a write error is emitted as an `'error'` event on
[`consoleProvider.stream`][].

### `consoleProvider.flushSync()`

<!-- YAML
added: REPLACEME
-->

* Returns: {undefined}

Writes buffered records synchronously. Throws write errors.

## Class: `EventProvider`

<!-- YAML
added: REPLACEME
-->

* Extends: {EventEmitter}

For each enabled log event, the `EventProvider` first checks for listeners whose
event name exactly matches the level name. If any exist, it emits the event using
the level name. Otherwise, it emits a `'log'` event. Event selection is based
only on the level name, not its numeric value. The provider does not buffer log
events, so events emitted without a matching or fallback listener are discarded.

### `new EventProvider([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `level` {string|Object} The minimum enabled level. **Default:** `'trace'`.

### Event: `'<level name>'`

<!-- YAML
added: REPLACEME
-->

* `event` {Object} The structured log event.

Emitted synchronously when the provider has a listener for the exact level name.
This event takes precedence over the `'log'` event.

```mjs
import { create, EventProvider } from 'node:logger';

const ep = new EventProvider();

ep.on('warn', (event) => {
  // Receives all warn logs
});

ep.on('log', (event) => {
  // Receives all other logs
});

const logger = create(ep);
logger.warn('warning!');
logger.info('info!');
```

### Event: `'log'`

<!-- YAML
added: REPLACEME
-->

* `event` {Object} The structured log event.

Emitted synchronously when the provider has no listener for the event's level
name.

### `eventProvider.level`

<!-- YAML
added: REPLACEME
-->

* {Object}

The minimum level descriptor. Set this property to a built-in level name or a
custom level descriptor to update the minimum level.

## Diagnostics channels

Every enabled log event is traced through the `nodejs:logger:log`
[`TracingChannel`][] while it is delivered to the logger's provider, whenever
the channel has subscribers. Tools such as APM agents only need to subscribe;
no change to how the application configures its loggers or providers is
needed. The underlying channels are:

* `tracing:nodejs:logger:log:start`: Published before the provider's `log()`
  method is called.
* `tracing:nodejs:logger:log:end`: Published after the provider's `log()`
  method returns or throws.
* `tracing:nodejs:logger:log:error`: Published, before `end`, if the
  provider's `log()` method throws.

The message published to each channel is an object with the following
properties:

* `event` {Object} The [log event][] passed to the provider. This is the real
  event object, not a copy.
* `context` {Object} The context passed to the provider, containing the
  logger's `name` and `bindings`.
* `error` {any} Set if the provider's `log()` method throws.
* `result` {any} Set to the return value of the provider's `log()` method.

The same message object is published to every channel for a given event, so
`start` subscribers can modify the event before the provider receives it, and
`end` subscribers can restore it afterwards. When the channel has subscribers,
`event.attributes` is always a new, mutable object, even if no attributes were
passed. `event.bindings` may be the logger's shared, frozen bindings, so it must
be replaced rather than modified:

```cjs
const { tracingChannel } = require('node:diagnostics_channel');

const original = new WeakMap();
tracingChannel('nodejs:logger:log').subscribe({
  start(message) {
    const { event } = message;
    event.attributes.traceId = getCurrentTraceId();
    original.set(message, event.bindings);
    event.bindings = { ...event.bindings, service: 'checkout' };
  },
  end(message) {
    message.event.bindings = original.get(message);
  },
  asyncStart() {},
  asyncEnd() {},
  error() {},
});
```

Stores bound to the `start` channel with [`channel.bindStore()`][] are active
while the provider runs.

Only events that the logger's provider enables are published. Events for
disabled levels are discarded before an event is composed, so they never reach
the channel.

## `logger.levels`

<!-- YAML
added: REPLACEME
-->

* {Object}

Immutable descriptors for the built-in levels:

| Name    | Value |
| ------- | ----: |
| `trace` |    10 |
| `debug` |    20 |
| `info`  |    30 |
| `warn`  |    40 |
| `error` |    50 |
| `fatal` |    60 |

[`'defaultLoggerProviderChanged'`]: #event-defaultloggerproviderchanged
[`--experimental-logger`]: cli.md#--experimental-logger
[`@nodejs/logger`]: https://github.com/nodejs/logger
[`AggregateProvider`]: #class-aggregateprovider
[`ConsoleProvider`]: #class-consoleprovider
[`EventProvider`]: #class-eventprovider
[`JSON.stringify()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/stringify
[`TracingChannel`]: diagnostics_channel.md#class-tracingchannel
[`channel.bindStore()`]: diagnostics_channel.md#channelbindstorestore-transform
[`consoleProvider.flush()`]: #consoleproviderflushcallback
[`consoleProvider.flushSync()`]: #consoleproviderflushsync
[`consoleProvider.stream`]: #consoleproviderstream
[`fs.Utf8Stream`]: fs.md#class-fsutf8stream
[`logger.create()`]: #loggercreateprovider-options
[`logger.getDefaultProvider()`]: #loggergetdefaultprovider
[`logger.setDefaultProvider()`]: #loggersetdefaultproviderprovider
[`util.inspect()`]: util.md#utilinspectobject-options
[`worker.terminate()`]: worker_threads.md#workerterminate
[log event]: #log-events
