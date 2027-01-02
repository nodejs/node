# Diagnostics Channel

<!-- YAML
added:
  - v15.1.0
  - v14.17.0
changes:
  - version:
      - v19.2.0
      - v18.13.0
    pr-url: https://github.com/nodejs/node/pull/45290
    description: diagnostics_channel is now Stable.
-->

<!--introduced_in=v15.1.0-->

> Stability: 2 - Stable

<!-- source_link=lib/diagnostics_channel.js -->

The `node:diagnostics_channel` module provides an API to create named channels
to report arbitrary message data for diagnostics purposes.

It can be accessed using:

```mjs
import diagnostics_channel from 'node:diagnostics_channel';
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');
```

It is intended that a module writer wanting to report diagnostics messages
will create one or many top-level channels to report messages through.
Channels may also be acquired at runtime but it is not encouraged
due to the additional overhead of doing so. Channels may be exported for
convenience, but as long as the name is known it can be acquired anywhere.

If you intend for your module to produce diagnostics data for others to
consume it is recommended that you include documentation of what named
channels are used along with the shape of the message data. Channel names
should generally include the module name to avoid collisions with data from
other modules.

## Public API

### Overview

Following is a simple overview of the public API.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

// Get a reusable channel object
const channel = diagnostics_channel.channel('my-channel');

function onMessage(message, name) {
  // Received data
}

// Subscribe to the channel
diagnostics_channel.subscribe('my-channel', onMessage);

// Check if the channel has an active subscriber
if (channel.hasSubscribers) {
  // Publish data to the channel
  channel.publish({
    some: 'data',
  });
}

// Unsubscribe from the channel
diagnostics_channel.unsubscribe('my-channel', onMessage);
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

// Get a reusable channel object
const channel = diagnostics_channel.channel('my-channel');

function onMessage(message, name) {
  // Received data
}

// Subscribe to the channel
diagnostics_channel.subscribe('my-channel', onMessage);

// Check if the channel has an active subscriber
if (channel.hasSubscribers) {
  // Publish data to the channel
  channel.publish({
    some: 'data',
  });
}

// Unsubscribe from the channel
diagnostics_channel.unsubscribe('my-channel', onMessage);
```

#### `diagnostics_channel.hasSubscribers(name)`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
-->

* `name` {string|symbol} The channel name
* Returns: {boolean} If there are active subscribers

Check if there are active subscribers to the named channel. This is helpful if
the message you want to send might be expensive to prepare.

This API is optional but helpful when trying to publish messages from very
performance-sensitive code.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

if (diagnostics_channel.hasSubscribers('my-channel')) {
  // There are subscribers, prepare and publish message
}
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

if (diagnostics_channel.hasSubscribers('my-channel')) {
  // There are subscribers, prepare and publish message
}
```

#### `diagnostics_channel.channel(name)`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
-->

* `name` {string|symbol} The channel name
* Returns: {Channel} The named channel object

This is the primary entry-point for anyone wanting to publish to a named
channel. It produces a channel object which is optimized to reduce overhead at
publish time as much as possible.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channel = diagnostics_channel.channel('my-channel');
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channel = diagnostics_channel.channel('my-channel');
```

#### `diagnostics_channel.subscribe(name, onMessage)`

<!-- YAML
added:
 - v18.7.0
 - v16.17.0
-->

* `name` {string|symbol} The channel name
* `onMessage` {Function} The handler to receive channel messages
  * `message` {any} The message data
  * `name` {string|symbol} The name of the channel

Register a message handler to subscribe to this channel. This message handler
will be run synchronously whenever a message is published to the channel. Any
errors thrown in the message handler will trigger an [`'uncaughtException'`][].

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

diagnostics_channel.subscribe('my-channel', (message, name) => {
  // Received data
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

diagnostics_channel.subscribe('my-channel', (message, name) => {
  // Received data
});
```

#### `diagnostics_channel.unsubscribe(name, onMessage)`

<!-- YAML
added:
 - v18.7.0
 - v16.17.0
-->

* `name` {string|symbol} The channel name
* `onMessage` {Function} The previous subscribed handler to remove
* Returns: {boolean} `true` if the handler was found, `false` otherwise.

Remove a message handler previously registered to this channel with
[`diagnostics_channel.subscribe(name, onMessage)`][].

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

function onMessage(message, name) {
  // Received data
}

diagnostics_channel.subscribe('my-channel', onMessage);

diagnostics_channel.unsubscribe('my-channel', onMessage);
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

function onMessage(message, name) {
  // Received data
}

diagnostics_channel.subscribe('my-channel', onMessage);

diagnostics_channel.unsubscribe('my-channel', onMessage);
```

#### `diagnostics_channel.bypass(key, fn[, thisArg[, ...args]])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.1 - Active development

* `key` {symbol|Object} The bypass identity token. Subscribers and
  stores registered with the same `bypassId` value will be skipped
  while this function executes.
* `fn` {Function} The function to run with bypass active.
* `thisArg` {any} The receiver to use for the function call.
* `...args` {any} Optional arguments to pass to the function.
* Returns: {any} The return value of `fn`.

Calls `fn` and skips any channel subscribers or bound stores that
were registered with a matching `bypassId` key. The skip behavior
also applies to any async continuations (Promises, timers,
microtasks) within `fn`.

Subscribers and stores registered with `bypassId` run after all
regular subscribers and stores on the same channel, regardless of
registration order. This applies to both `publish()` and `runStores()`.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';
import { request } from 'node:http';

const { channel, bypass } = diagnostics_channel;

// A unique token identifying this APM tool
const kMyTracer = Symbol('my-tracer');

// Subscribe to HTTP requests, but opt into bypass
channel('http.client.request.start').subscribe((message) => {
  console.log('HTTP request:', message.url);
}, { bypassId: kMyTracer });

// When exporting traces internally, use bypass() so the
// above subscriber is NOT triggered for this internal request
function exportTraces(data) {
  bypass(kMyTracer, () => {
    // This HTTP request will NOT trigger the subscriber above
    const req = request('https://my-apm-backend.example.com/traces', {
      method: 'POST',
    });
    req.end();
  });
}
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');
const { request } = require('node:http');

const { channel, bypass } = diagnostics_channel;

// A unique token identifying this APM tool
const kMyTracer = Symbol('my-tracer');

// Subscribe to HTTP requests, but opt into bypass
channel('http.client.request.start').subscribe((message) => {
  console.log('HTTP request:', message.url);
}, { bypassId: kMyTracer });

// When exporting traces internally, use bypass() so the
// above subscriber is NOT triggered for this internal request
function exportTraces(data) {
  bypass(kMyTracer, () => {
    // This HTTP request will NOT trigger the subscriber above
    const req = request('https://my-apm-backend.example.com/traces', {
      method: 'POST',
    });
    req.end();
  });
}
```

Without `bypass()`, the internal `exportTraces()` HTTP request
would trigger the subscriber, which would try to export a trace
of the export, causing infinite recursion.

The bypass context propagates across async boundaries:

```mjs
// bypass() works across Promise boundaries
await bypass(kMyTracer, async () => {
  await someAsyncOperation(); // still bypassed
  channel('http.client.request.start').publish({}); // subscriber skipped
});

// And across timers
bypass(kMyTracer, () => {
  setImmediate(() => {
    // Still bypassed here
    channel('http.client.request.start').publish({});
  });
});
```

```cjs
(async () => {
  await bypass(kMyTracer, async () => {
    await someAsyncOperation();
    channel('http.client.request.start').publish({});
  });
  bypass(kMyTracer, () => {
    setImmediate(() => {
      channel('http.client.request.start').publish({});
    });
  });
})();
```

Multiple tools can each use their own `bypassId` without
interfering with each other:

```mjs
const kToolA = Symbol('tool-a');
const kToolB = Symbol('tool-b');

channel('http.client.request.start').subscribe(handlerA, { bypassId: kToolA });
channel('http.client.request.start').subscribe(handlerB, { bypassId: kToolB });

// Only handlerA is skipped, handlerB still fires
bypass(kToolA, () => {
  channel('http.client.request.start').publish({});
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const { channel, bypass } = diagnostics_channel;

const kToolA = Symbol('tool-a');
const kToolB = Symbol('tool-b');

channel('http.client.request.start').subscribe(handlerA, { bypassId: kToolA });
channel('http.client.request.start').subscribe(handlerB, { bypassId: kToolB });

// Only handlerA is skipped, handlerB still fires
bypass(kToolA, () => {
  channel('http.client.request.start').publish({});
});
```

#### `diagnostics_channel.tracingChannel(nameOrChannels)`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
changes:
  - version: v26.8.0
    pr-url: https://github.com/nodejs/node/pull/64525
    description: Marked as stable.
-->

> Stability: 2 - Stable

* `nameOrChannels` {string|TracingChannel} Channel name or
  object containing all the [TracingChannel Channels][]
* Returns: {TracingChannel} Collection of channels to trace with

Creates a [`TracingChannel`][] wrapper for the given
[TracingChannel Channels][]. If a name is given, the corresponding tracing
channels will be created in the form of `tracing:${name}:${eventType}` where
`eventType` corresponds to the types of [TracingChannel Channels][].

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channelsByName = diagnostics_channel.tracingChannel('my-channel');

// or...

const channelsByCollection = diagnostics_channel.tracingChannel({
  start: diagnostics_channel.channel('tracing:my-channel:start'),
  end: diagnostics_channel.channel('tracing:my-channel:end'),
  asyncStart: diagnostics_channel.channel('tracing:my-channel:asyncStart'),
  asyncEnd: diagnostics_channel.channel('tracing:my-channel:asyncEnd'),
  error: diagnostics_channel.channel('tracing:my-channel:error'),
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channelsByName = diagnostics_channel.tracingChannel('my-channel');

// or...

const channelsByCollection = diagnostics_channel.tracingChannel({
  start: diagnostics_channel.channel('tracing:my-channel:start'),
  end: diagnostics_channel.channel('tracing:my-channel:end'),
  asyncStart: diagnostics_channel.channel('tracing:my-channel:asyncStart'),
  asyncEnd: diagnostics_channel.channel('tracing:my-channel:asyncEnd'),
  error: diagnostics_channel.channel('tracing:my-channel:error'),
});
```

#### `diagnostics_channel.boundedChannel(nameOrChannels)`

<!-- YAML
added: v26.1.0
-->

> Stability: 1 - Experimental

* `nameOrChannels` {string|BoundedChannel} Channel name or
  object containing all the [BoundedChannel Channels][]
* Returns: {BoundedChannel} Collection of channels to trace with

Creates a [`BoundedChannel`][] wrapper for the given channels. If a name is
given, the corresponding channels will be created in the form of
`tracing:${name}:${eventType}` where `eventType` is `start` or `end`.

A `BoundedChannel` is a simplified version of [`TracingChannel`][] that only
traces synchronous operations. It only has `start` and `end` events, without
`asyncStart`, `asyncEnd`, or `error` events, making it suitable for tracing
operations that don't involve asynchronous continuations or error handling.

```mjs
import { boundedChannel, channel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

// or...

const wc2 = boundedChannel({
  start: channel('tracing:my-operation:start'),
  end: channel('tracing:my-operation:end'),
});
```

```cjs
const { boundedChannel, channel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

// or...

const wc2 = boundedChannel({
  start: channel('tracing:my-operation:start'),
  end: channel('tracing:my-operation:end'),
});
```

### Class: `Channel`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
-->

The class `Channel` represents an individual named channel within the data
pipeline. It is used to track subscribers and to publish messages when there
are subscribers present. It exists as a separate object to avoid channel
lookups at publish time, enabling very fast publish speeds and allowing
for heavy use while incurring very minimal cost. Channels are created with
[`diagnostics_channel.channel(name)`][], constructing a channel directly
with `new Channel(name)` is not supported.

#### `channel.hasSubscribers`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
-->

* Returns: {boolean} If there are active subscribers

Check if there are active subscribers to this channel. This is helpful if
the message you want to send might be expensive to prepare.

This API is optional but helpful when trying to publish messages from very
performance-sensitive code.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channel = diagnostics_channel.channel('my-channel');

if (channel.hasSubscribers) {
  // There are subscribers, prepare and publish message
}
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channel = diagnostics_channel.channel('my-channel');

if (channel.hasSubscribers) {
  // There are subscribers, prepare and publish message
}
```

#### `channel.publish(message)`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
-->

* `message` {any} The message to send to the channel subscribers

Publish a message to any subscribers to the channel. This will trigger
message handlers synchronously so they will execute within the same context.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channel = diagnostics_channel.channel('my-channel');

channel.publish({
  some: 'message',
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channel = diagnostics_channel.channel('my-channel');

channel.publish({
  some: 'message',
});
```

#### `channel.subscribe(onMessage[, options])`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/63651
    description: Added `options.bypassId` parameter.
  - version:
    - v24.8.0
    - v22.20.0
    pr-url: https://github.com/nodejs/node/pull/59758
    description: Deprecation revoked.
  - version:
    - v18.7.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/44943
    description: Documentation-only deprecation.
-->

* `onMessage` {Function} The handler to receive channel messages
  * `message` {any} The message data
  * `name` {string|symbol} The name of the channel
* `options` {Object}
  * `bypassId` {symbol|Object} An optional identity token. When
    provided, this subscriber will be skipped while
    [`diagnostics_channel.bypass()`][] is active with the same key.
    Subscribers registered with `bypassId` run after all regular
    subscribers on the same channel, regardless of registration order.

Register a message handler to subscribe to this channel. This message handler
will be run synchronously whenever a message is published to the channel. Any
errors thrown in the message handler will trigger an [`'uncaughtException'`][].

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channel = diagnostics_channel.channel('my-channel');

channel.subscribe((message, name) => {
  // Received data
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channel = diagnostics_channel.channel('my-channel');

channel.subscribe((message, name) => {
  // Received data
});
```

See [`diagnostics_channel.bypass()`][] for usage with `bypassId`.

#### `channel.unsubscribe(onMessage)`

<!-- YAML
added:
 - v15.1.0
 - v14.17.0
changes:
  - version:
    - v24.8.0
    - v22.20.0
    pr-url: https://github.com/nodejs/node/pull/59758
    description: Deprecation revoked.
  - version:
    - v18.7.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/44943
    description: Documentation-only deprecation.
  - version:
    - v17.1.0
    - v16.14.0
    - v14.19.0
    pr-url: https://github.com/nodejs/node/pull/40433
    description: Added return value. Added to channels without subscribers.
-->

* `onMessage` {Function} The previous subscribed handler to remove
* Returns: {boolean} `true` if the handler was found, `false` otherwise.

Remove a message handler previously registered to this channel with
[`channel.subscribe(onMessage)`][].

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channel = diagnostics_channel.channel('my-channel');

function onMessage(message, name) {
  // Received data
}

channel.subscribe(onMessage);

channel.unsubscribe(onMessage);
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channel = diagnostics_channel.channel('my-channel');

function onMessage(message, name) {
  // Received data
}

channel.subscribe(onMessage);

channel.unsubscribe(onMessage);
```

#### `channel.bindStore(store[, transform[, options]])`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/63651
    description: Added `options.bypassId` parameter.
-->

> Stability: 1 - Experimental

* `store` {AsyncLocalStorage} The store to which to bind the context data
* `transform` {Function} Transform context data before setting the store context
* `options` {Object}
  * `bypassId` {symbol|Object} An optional identity token. When
    provided, this bound store will be skipped while
    [`diagnostics_channel.bypass()`][] is active with the same key.
    Stores registered with `bypassId` run after all regular stores
    on the same channel, regardless of registration order.

When [`channel.runStores(context, ...)`][] is called, the given context data
will be applied to any store bound to the channel. If the store has already been
bound the previous `transform` function will be replaced with the new one.
Rebinding a store with or without `bypassId` moves it between the regular and
bypass groups.
The `transform` function may be omitted to set the given context data as the
context directly.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';
import { AsyncLocalStorage } from 'node:async_hooks';

const store = new AsyncLocalStorage();

const channel = diagnostics_channel.channel('my-channel');

channel.bindStore(store, (data) => {
  return { data };
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');
const { AsyncLocalStorage } = require('node:async_hooks');

const store = new AsyncLocalStorage();

const channel = diagnostics_channel.channel('my-channel');

channel.bindStore(store, (data) => {
  return { data };
});
```

See [`diagnostics_channel.bypass()`][] for usage with `bypassId`.

#### `channel.unbindStore(store)`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
-->

> Stability: 1 - Experimental

* `store` {AsyncLocalStorage} The store to unbind from the channel.
* Returns: {boolean} `true` if the store was found, `false` otherwise.

Remove a message handler previously registered to this channel with
[`channel.bindStore(store)`][].

```mjs
import diagnostics_channel from 'node:diagnostics_channel';
import { AsyncLocalStorage } from 'node:async_hooks';

const store = new AsyncLocalStorage();

const channel = diagnostics_channel.channel('my-channel');

channel.bindStore(store);
channel.unbindStore(store);
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');
const { AsyncLocalStorage } = require('node:async_hooks');

const store = new AsyncLocalStorage();

const channel = diagnostics_channel.channel('my-channel');

channel.bindStore(store);
channel.unbindStore(store);
```

#### `channel.runStores(context, fn[, thisArg[, ...args]])`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
-->

> Stability: 1 - Experimental

* `context` {any} Message to send to subscribers and bind to stores
* `fn` {Function} Handler to run within the entered storage context
* `thisArg` {any} The receiver to be used for the function call.
* `...args` {any} Optional arguments to pass to the function.

Applies the given data to any AsyncLocalStorage instances bound to the channel
for the duration of the given function, then publishes to the channel within
the scope of that data is applied to the stores.

If a transform function was given to [`channel.bindStore(store)`][] it will be
applied to transform the message data before it becomes the context value for
the store. The prior storage context is accessible from within the transform
function in cases where context linking is required.

The context applied to the store should be accessible in any async code which
continues from execution which began during the given function, however
there are some situations in which [context loss][] may occur.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';
import { AsyncLocalStorage } from 'node:async_hooks';

const store = new AsyncLocalStorage();

const channel = diagnostics_channel.channel('my-channel');

channel.bindStore(store, (message) => {
  const parent = store.getStore();
  return new Span(message, parent);
});
channel.runStores({ some: 'message' }, () => {
  store.getStore(); // Span({ some: 'message' })
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');
const { AsyncLocalStorage } = require('node:async_hooks');

const store = new AsyncLocalStorage();

const channel = diagnostics_channel.channel('my-channel');

channel.bindStore(store, (message) => {
  const parent = store.getStore();
  return new Span(message, parent);
});
channel.runStores({ some: 'message' }, () => {
  store.getStore(); // Span({ some: 'message' })
});
```

#### `channel.withStoreScope(data)`

<!-- YAML
added: v26.1.0
-->

> Stability: 1 - Experimental

* `data` {any} Message to bind to stores
* Returns: {RunStoresScope} Disposable scope object

Creates a disposable scope that binds the given data to any AsyncLocalStorage
instances bound to the channel and publishes it to subscribers. The scope
automatically restores the previous storage contexts when disposed.

This method enables the use of JavaScript's explicit resource management
(`using` syntax with `Symbol.dispose`) to manage store contexts without
closure wrapping.

```mjs
import { channel } from 'node:diagnostics_channel';
import { AsyncLocalStorage } from 'node:async_hooks';

const store = new AsyncLocalStorage();
const ch = channel('my-channel');

ch.bindStore(store, (message) => {
  return { ...message, timestamp: Date.now() };
});

{
  using scope = ch.withStoreScope({ request: 'data' });
  // Store is entered, data is published
  console.log(store.getStore()); // { request: 'data', timestamp: ... }
}
// Store is automatically restored on scope exit
```

```cjs
const { channel } = require('node:diagnostics_channel');
const { AsyncLocalStorage } = require('node:async_hooks');

const store = new AsyncLocalStorage();
const ch = channel('my-channel');

ch.bindStore(store, (message) => {
  return { ...message, timestamp: Date.now() };
});

{
  using scope = ch.withStoreScope({ request: 'data' });
  // Store is entered, data is published
  console.log(store.getStore()); // { request: 'data', timestamp: ... }
}
// Store is automatically restored on scope exit
```

### Class: `RunStoresScope`

<!-- YAML
added: v26.1.0
-->

> Stability: 1 - Experimental

The class `RunStoresScope` represents a disposable scope created by
[`channel.withStoreScope(data)`][]. It manages the lifecycle of store
contexts and ensures they are properly restored when the scope exits.

The scope must be used with the `using` syntax to ensure proper disposal.

### Class: `TracingChannel`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
changes:
  - version: v26.8.0
    pr-url: https://github.com/nodejs/node/pull/64525
    description: Marked as stable.
-->

> Stability: 2 - Stable

The class `TracingChannel` is a collection of [TracingChannel Channels][] which
together express a single traceable action. It is used to formalize and
simplify the process of producing events for tracing application flow.
[`diagnostics_channel.tracingChannel()`][] is used to construct a
`TracingChannel`. As with `Channel` it is recommended to create and reuse a
single `TracingChannel` at the top-level of the file rather than creating them
dynamically.

#### `tracingChannel.subscribe(subscribers[, options])`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/63651
    description: Added `options.bypassId` parameter.
-->

* `subscribers` {Object} Set of [TracingChannel Channels][] subscribers
  * `start` {Function} The [`start` event][] subscriber
  * `end` {Function} The [`end` event][] subscriber
  * `asyncStart` {Function} The [`asyncStart` event][] subscriber
  * `asyncEnd` {Function} The [`asyncEnd` event][] subscriber
  * `error` {Function} The [`error` event][] subscriber
* `options` {Object}
  * `bypassId` {symbol|Object} An optional identity token. When
    provided, ALL handlers (start, end, asyncStart, asyncEnd, error)
    will be skipped while [`diagnostics_channel.bypass()`][] is
    active with the same key.

Helper to subscribe a collection of functions to the corresponding channels.
This is the same as calling [`channel.subscribe(onMessage)`][] on each channel
individually.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.subscribe({
  start(message) {
    // Handle start message
  },
  end(message) {
    // Handle end message
  },
  asyncStart(message) {
    // Handle asyncStart message
  },
  asyncEnd(message) {
    // Handle asyncEnd message
  },
  error(message) {
    // Handle error message
  },
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.subscribe({
  start(message) {
    // Handle start message
  },
  end(message) {
    // Handle end message
  },
  asyncStart(message) {
    // Handle asyncStart message
  },
  asyncEnd(message) {
    // Handle asyncEnd message
  },
  error(message) {
    // Handle error message
  },
});
```

To opt all TracingChannel handlers into bypass behavior:

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const { tracingChannel, bypass } = diagnostics_channel;
const kMyTool = Symbol('my-tool');
const tc = tracingChannel('my-operation');

// All TracingChannel events skipped when bypass(kMyTool) is active
tc.subscribe({
  start(message) { /* ... */ },
  end(message) { /* ... */ },
  asyncStart(message) { /* ... */ },
  asyncEnd(message) { /* ... */ },
}, { bypassId: kMyTool });

bypass(kMyTool, () => {
  tc.traceSync(() => {
    // Start and end handlers are NOT called
  });
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const { tracingChannel, bypass } = diagnostics_channel;
const kMyTool = Symbol('my-tool');
const tc = tracingChannel('my-operation');

// All TracingChannel events skipped when bypass(kMyTool) is active
tc.subscribe({
  start(message) { /* ... */ },
  end(message) { /* ... */ },
  asyncStart(message) { /* ... */ },
  asyncEnd(message) { /* ... */ },
}, { bypassId: kMyTool });

bypass(kMyTool, () => {
  tc.traceSync(() => {
    // Start and end handlers are NOT called
  });
});
```

#### `tracingChannel.unsubscribe(subscribers)`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
-->

* `subscribers` {Object} Set of [TracingChannel Channels][] subscribers
  * `start` {Function} The [`start` event][] subscriber
  * `end` {Function} The [`end` event][] subscriber
  * `asyncStart` {Function} The [`asyncStart` event][] subscriber
  * `asyncEnd` {Function} The [`asyncEnd` event][] subscriber
  * `error` {Function} The [`error` event][] subscriber
* Returns: {boolean} `true` if all handlers were successfully unsubscribed,
  and `false` otherwise.

Helper to unsubscribe a collection of functions from the corresponding channels.
This is the same as calling [`channel.unsubscribe(onMessage)`][] on each channel
individually.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.unsubscribe({
  start(message) {
    // Handle start message
  },
  end(message) {
    // Handle end message
  },
  asyncStart(message) {
    // Handle asyncStart message
  },
  asyncEnd(message) {
    // Handle asyncEnd message
  },
  error(message) {
    // Handle error message
  },
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.unsubscribe({
  start(message) {
    // Handle start message
  },
  end(message) {
    // Handle end message
  },
  asyncStart(message) {
    // Handle asyncStart message
  },
  asyncEnd(message) {
    // Handle asyncEnd message
  },
  error(message) {
    // Handle error message
  },
});
```

#### `tracingChannel.traceSync(fn[, context[, thisArg[, ...args]]])`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
-->

* `fn` {Function} Function to wrap a trace around
* `context` {Object} Shared object to correlate events through
* `thisArg` {any} The receiver to be used for the function call
* `...args` {any} Optional arguments to pass to the function
* Returns: {any} The return value of the given function

Trace a synchronous function call. This will always produce a [`start` event][]
and [`end` event][] around the execution and may produce an [`error` event][]
if the given function throws an error. This will run the given function using
[`channel.runStores(context, ...)`][] on the `start` channel which ensures all
events should have any bound stores set to match this trace context.

To ensure only correct trace graphs are formed, events will only be published
if subscribers are present prior to starting the trace. Subscriptions which are
added after the trace begins will not receive future events from that trace,
only future traces will be seen.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.traceSync(() => {
  // Do something
}, {
  some: 'thing',
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.traceSync(() => {
  // Do something
}, {
  some: 'thing',
});
```

#### `tracingChannel.tracePromise(fn[, context[, thisArg[, ...args]]])`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
changes:
  - version: v26.5.0
    pr-url: https://github.com/nodejs/node/pull/62407
    description: Non-native-Promise thenables are now returned as-is,
                 preserving their original type and methods.
  - version: v26.0.0
    pr-url: https://github.com/nodejs/node/pull/61766
    description: Non-thenables will be returned with a warning.
-->

* `fn` {Function} Function to wrap a trace around
* `context` {Object} Shared object to correlate trace events through
* `thisArg` {any} The receiver to be used for the function call
* `...args` {any} Optional arguments to pass to the function
* Returns: {any} The return value of the given function. If the return value
  is a Promise or thenable, tracing events will be published when it settles.
  If the return value is not a Promise or thenable, it is returned as-is and
  a warning is emitted.

Trace an asynchronous function call which returns a {Promise} or
[thenable object][]. This will always produce a [`start` event][] and
[`end` event][] around the synchronous portion of the function execution, and
will produce an [`asyncStart` event][] and [`asyncEnd` event][] when the
returned promise is resolved or rejected. It may also produce an
[`error` event][] if the given function throws an error or the returned promise
is rejected. This will run the given function using
[`channel.runStores(context, ...)`][] on the `start` channel which ensures all
events should have any bound stores set to match this trace context.

If the value returned by `fn` is not a Promise or thenable, then it will be
returned with a warning, and no `asyncStart` or `asyncEnd` events will be
produced.

To ensure only correct trace graphs are formed, events will only be published
if subscribers are present prior to starting the trace. Subscriptions which are
added after the trace begins will not receive future events from that trace,
only future traces will be seen.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.tracePromise(async () => {
  // Do something
}, {
  some: 'thing',
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.tracePromise(async () => {
  // Do something
}, {
  some: 'thing',
});
```

#### `tracingChannel.traceCallback(fn[, position[, context[, thisArg[, ...args]]]])`

<!-- YAML
added:
 - v19.9.0
 - v18.19.0
-->

* `fn` {Function} callback using function to wrap a trace around
* `position` {number} Zero-indexed argument position of expected callback
  (defaults to last argument if `undefined` is passed)
* `context` {Object} Shared object to correlate trace events through (defaults
  to `{}` if `undefined` is passed)
* `thisArg` {any} The receiver to be used for the function call
* `...args` {any} arguments to pass to the function (must include the callback)
* Returns: {any} The return value of the given function

Trace a callback-receiving function call. The callback is expected to follow
the error as first arg convention typically used. This will always produce a
[`start` event][] and [`end` event][] around the synchronous portion of the
function execution, and will produce a [`asyncStart` event][] and
[`asyncEnd` event][] around the callback execution. It may also produce an
[`error` event][] if the given function throws or the first argument passed to
the callback is set. This will run the given function using
[`channel.runStores(context, ...)`][] on the `start` channel which ensures all
events should have any bound stores set to match this trace context.

To ensure only correct trace graphs are formed, events will only be published
if subscribers are present prior to starting the trace. Subscriptions which are
added after the trace begins will not receive future events from that trace,
only future traces will be seen.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.traceCallback((arg1, callback) => {
  // Do something
  callback(null, 'result');
}, 1, {
  some: 'thing',
}, thisArg, arg1, callback);
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channels = diagnostics_channel.tracingChannel('my-channel');

channels.traceCallback((arg1, callback) => {
  // Do something
  callback(null, 'result');
}, 1, {
  some: 'thing',
}, thisArg, arg1, callback);
```

The callback will also be run with [`channel.runStores(context, ...)`][] which
enables context loss recovery in some cases.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';
import { AsyncLocalStorage } from 'node:async_hooks';

const channels = diagnostics_channel.tracingChannel('my-channel');
const myStore = new AsyncLocalStorage();

// The start channel sets the initial store data to something
// and stores that store data value on the trace context object
channels.start.bindStore(myStore, (data) => {
  const span = new Span(data);
  data.span = span;
  return span;
});

// Then asyncStart can restore from that data it stored previously
channels.asyncStart.bindStore(myStore, (data) => {
  return data.span;
});
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');
const { AsyncLocalStorage } = require('node:async_hooks');

const channels = diagnostics_channel.tracingChannel('my-channel');
const myStore = new AsyncLocalStorage();

// The start channel sets the initial store data to something
// and stores that store data value on the trace context object
channels.start.bindStore(myStore, (data) => {
  const span = new Span(data);
  data.span = span;
  return span;
});

// Then asyncStart can restore from that data it stored previously
channels.asyncStart.bindStore(myStore, (data) => {
  return data.span;
});
```

#### `tracingChannel.hasSubscribers`

<!-- YAML
added:
 - v22.0.0
 - v20.13.0
-->

* Returns: {boolean} `true` if any of the individual channels has a subscriber,
  `false` if not.

This is a helper method available on a [`TracingChannel`][] instance to check if
any of the [TracingChannel Channels][] have subscribers. A `true` is returned if
any of them have at least one subscriber, a `false` is returned otherwise.

```mjs
import diagnostics_channel from 'node:diagnostics_channel';

const channels = diagnostics_channel.tracingChannel('my-channel');

if (channels.hasSubscribers) {
  // Do something
}
```

```cjs
const diagnostics_channel = require('node:diagnostics_channel');

const channels = diagnostics_channel.tracingChannel('my-channel');

if (channels.hasSubscribers) {
  // Do something
}
```

### Class: `BoundedChannel`

<!-- YAML
added: v26.1.0
-->

> Stability: 1 - Experimental

The class `BoundedChannel` is a simplified version of [`TracingChannel`][] that
only traces synchronous operations. It consists of two channels (`start` and
`end`) instead of five, omitting the `asyncStart`, `asyncEnd`, and `error`
events. This makes it suitable for tracing operations that don't involve
asynchronous continuations or error handling.

Like `TracingChannel`, it is recommended to create and reuse a single
`BoundedChannel` at the top-level of the file rather than creating them
dynamically.

#### `boundedChannel.hasSubscribers`

<!-- YAML
added: v26.1.0
-->

* Returns: {boolean} `true` if any of the individual channels has a subscriber,
  `false` if not.

Check if any of the `start` or `end` channels have subscribers.

```mjs
import { boundedChannel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

if (wc.hasSubscribers) {
  // There are subscribers, perform traced operation
}
```

```cjs
const { boundedChannel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

if (wc.hasSubscribers) {
  // There are subscribers, perform traced operation
}
```

#### `boundedChannel.subscribe(handlers[, options])`

<!-- YAML
added: v26.1.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/63651
    description: Added `options.bypassId` parameter.
-->

* `handlers` {Object} Set of channel subscribers
  * `start` {Function} The start event subscriber
  * `end` {Function} The end event subscriber
* `options` {Object}
  * `bypassId` {symbol|Object} An optional identity token. When
    provided, this subscriber will be skipped while
    [`diagnostics_channel.bypass()`][] is active with the same key.
    Subscribers registered with `bypassId` run after all regular
    subscribers on the same channel, regardless of registration order.

Subscribe to the bounded channel events. This is equivalent to calling
[`channel.subscribe(onMessage)`][] on each channel individually.

```mjs
import { boundedChannel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

wc.subscribe({
  start(message) {
    // Handle start
  },
  end(message) {
    // Handle end
  },
});
```

```cjs
const { boundedChannel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

wc.subscribe({
  start(message) {
    // Handle start
  },
  end(message) {
    // Handle end
  },
});
```

#### `boundedChannel.unsubscribe(handlers)`

<!-- YAML
added: v26.1.0
-->

* `handlers` {Object} Set of channel subscribers
  * `start` {Function} The start event subscriber
  * `end` {Function} The end event subscriber
* Returns: {boolean} `true` if all handlers were successfully unsubscribed,
  `false` otherwise.

Unsubscribe from the bounded channel events. This is equivalent to calling
[`channel.unsubscribe(onMessage)`][] on each channel individually.

```mjs
import { boundedChannel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

const handlers = {
  start(message) {},
  end(message) {},
};

wc.subscribe(handlers);
wc.unsubscribe(handlers);
```

```cjs
const { boundedChannel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

const handlers = {
  start(message) {},
  end(message) {},
};

wc.subscribe(handlers);
wc.unsubscribe(handlers);
```

#### `boundedChannel.run(context, fn[, thisArg[, ...args]])`

<!-- YAML
added: v26.1.0
-->

* `context` {Object} Shared object to correlate events through
* `fn` {Function} Function to wrap a trace around
* `thisArg` {any} The receiver to be used for the function call
* `...args` {any} Optional arguments to pass to the function
* Returns: {any} The return value of the given function

Trace a synchronous function call. This will produce a `start` event and `end`
event around the execution. This runs the given function using
[`channel.runStores(context, ...)`][] on the `start` channel which ensures all
events have any bound stores set to match this trace context.

```mjs
import { boundedChannel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

const result = wc.run({ operationId: '123' }, () => {
  // Perform operation
  return 42;
});
```

```cjs
const { boundedChannel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

const result = wc.run({ operationId: '123' }, () => {
  // Perform operation
  return 42;
});
```

#### `boundedChannel.withScope([context])`

<!-- YAML
added: v26.1.0
-->

* `context` {Object} Shared object to correlate events through
* Returns: {BoundedChannelScope} Disposable scope object

Create a disposable scope for tracing a synchronous operation using JavaScript's
explicit resource management (`using` syntax). The scope automatically publishes
`start` and `end` events, enters bound stores, and handles cleanup when disposed.

```mjs
import { boundedChannel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

const context = { operationId: '123' };
{
  using scope = wc.withScope(context);
  // Stores are entered, start event is published

  // Perform work and set result on context
  context.result = 42;
}
// End event is published, stores are restored automatically
```

```cjs
const { boundedChannel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

const context = { operationId: '123' };
{
  using scope = wc.withScope(context);
  // Stores are entered, start event is published

  // Perform work and set result on context
  context.result = 42;
}
// End event is published, stores are restored automatically
```

### Class: `BoundedChannelScope`

<!-- YAML
added: v26.1.0
-->

> Stability: 1 - Experimental

The class `BoundedChannelScope` represents a disposable scope created by
[`boundedChannel.withScope(context)`][]. It manages the lifecycle of a traced
operation, automatically publishing events and managing store contexts.

The scope must be used with the `using` syntax to ensure proper disposal.

```mjs
import { boundedChannel } from 'node:diagnostics_channel';

const wc = boundedChannel('my-operation');

const context = {};
{
  using scope = wc.withScope(context);
  // Start event is published, stores are entered
  context.result = performOperation();
  // End event is automatically published at end of block
}
```

```cjs
const { boundedChannel } = require('node:diagnostics_channel');

const wc = boundedChannel('my-operation');

const context = {};
{
  using scope = wc.withScope(context);
  // Start event is published, stores are entered
  context.result = performOperation();
  // End event is automatically published at end of block
}
```

### BoundedChannel Channels

A `BoundedChannel` consists of two diagnostics channels representing the
lifecycle of a scope created with the `using` syntax:

* `tracing:${name}:start` - Published when the `using` statement executes (scope creation)
* `tracing:${name}:end` - Published when exiting the block (scope disposal)

When using the `using` syntax with \[`boundedChannel.withScope([context])`]\[], the `start`
event is published immediately when the statement executes, and the `end` event
is automatically published when disposal occurs at the end of the block. All
events share the same context object, which can be extended with additional
properties like `result` during scope execution.

### TracingChannel Channels

A TracingChannel is a collection of several diagnostics\_channels representing
specific points in the execution lifecycle of a single traceable action. The
behavior is split into five diagnostics\_channels consisting of `start`,
`end`, `asyncStart`, `asyncEnd`, and `error`. A single traceable action will
share the same event object between all events, this can be helpful for
managing correlation through a weakmap.

These event objects will be extended with `result` or `error` values when
the task "completes". In the case of a synchronous task the `result` will be
the return value and the `error` will be anything thrown from the function.
With callback-based async functions the `result` will be the second argument
of the callback while the `error` will either be a thrown error visible in the
`end` event or the first callback argument in either of the `asyncStart` or
`asyncEnd` events.

To ensure only correct trace graphs are formed, events should only be published
if subscribers are present prior to starting the trace. Subscriptions which are
added after the trace begins should not receive future events from that trace,
only future traces will be seen.

Tracing channels should follow a naming pattern of:

* `tracing:module.class.method:start` or `tracing:module.function:start`
* `tracing:module.class.method:end` or `tracing:module.function:end`
* `tracing:module.class.method:asyncStart` or `tracing:module.function:asyncStart`
* `tracing:module.class.method:asyncEnd` or `tracing:module.function:asyncEnd`
* `tracing:module.class.method:error` or `tracing:module.function:error`

#### `start(event)`

* Name: `tracing:${name}:start`

The `start` event represents the point at which a function is called. At this
point the event data may contain function arguments or anything else available
at the very start of the execution of the function.

#### `end(event)`

* Name: `tracing:${name}:end`

The `end` event represents the point at which a function call returns a value.
In the case of an async function this is when the promise returned not when the
function itself makes a return statement internally. At this point, if the
traced function was synchronous the `result` field will be set to the return
value of the function. Alternatively, the `error` field may be present to
represent any thrown errors.

It is recommended to listen specifically to the `error` event to track errors
as it may be possible for a traceable action to produce multiple errors. For
example, an async task which fails may be started internally before the sync
part of the task then throws an error.

#### `asyncStart(event)`

* Name: `tracing:${name}:asyncStart`

The `asyncStart` event represents the callback or continuation of a traceable
function being reached. At this point things like callback arguments may be
available, or anything else expressing the "result" of the action.

For callbacks-based functions, the first argument of the callback will be
assigned to the `error` field, if not `undefined` or `null`, and the second
argument will be assigned to the `result` field.

For promises, the argument to the `resolve` path will be assigned to `result`
or the argument to the `reject` path will be assign to `error`.

It is recommended to listen specifically to the `error` event to track errors
as it may be possible for a traceable action to produce multiple errors. For
example, an async task which fails may be started internally before the sync
part of the task then throws an error.

#### `asyncEnd(event)`

* Name: `tracing:${name}:asyncEnd`

The `asyncEnd` event represents the callback of an asynchronous function
returning. It's not likely event data will change after the `asyncStart` event,
however it may be useful to see the point where the callback completes.

#### `error(event)`

* Name: `tracing:${name}:error`

The `error` event represents any error produced by the traceable function
either synchronously or asynchronously. If an error is thrown in the
synchronous portion of the traced function the error will be assigned to the
`error` field of the event and the `error` event will be triggered. If an error
is received asynchronously through a callback or promise rejection it will also
be assigned to the `error` field of the event and trigger the `error` event.

It is possible for a single traceable function call to produce errors multiple
times so this should be considered when consuming this event. For example, if
another async task is triggered internally which fails and then the sync part
of the function then throws and error two `error` events will be emitted, one
for the sync error and one for the async error.

### Built-in Channels

#### Console

> Stability: 1 - Experimental

##### Event: `'console.log'`

* `args` {any\[]}

Emitted when `console.log()` is called. Receives and array of the arguments
passed to `console.log()`.

##### Event: `'console.info'`

* `args` {any\[]}

Emitted when `console.info()` is called. Receives and array of the arguments
passed to `console.info()`.

##### Event: `'console.debug'`

* `args` {any\[]}

Emitted when `console.debug()` is called. Receives and array of the arguments
passed to `console.debug()`.

##### Event: `'console.warn'`

* `args` {any\[]}

Emitted when `console.warn()` is called. Receives and array of the arguments
passed to `console.warn()`.

##### Event: `'console.error'`

* `args` {any\[]}

Emitted when `console.error()` is called. Receives and array of the arguments
passed to `console.error()`.

#### Crypto

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

> Stability: 1 - Experimental

##### Event: `'crypto.fips.indicator'`

* `operation` {string} The provider-defined operation type.
* `reason` {string} The provider-defined description of why the operation is
  not approved.
* `blocked` {boolean} Whether an indicator callback blocked the operation.
* `count` {number} The number of matching pending indicator invocations
  represented by this message.
* `dropped` {number} The number of additional indicator invocations dropped
  before this message was delivered.

Emitted when the OpenSSL FIPS provider used by Node.js detects an operation that
is not FIPS approved after the corresponding provider check was relaxed. Such
operations are possible when the provider is configured for backwards
compatibility. The `operation` and `reason` values come from the provider and
should be treated as opaque strings rather than stable enumerations.

Start Node.js with [`--enable-fips-indicator-events`][] to enable this channel.
Without the option, subscribing does not install the OpenSSL callback and no
messages are published.

Subscribing to the channel is observation-only and never changes the result of
an operation. Node.js preserves the result from any native indicator callback
installed before Node.js initializes its crypto support. When
[`--force-fips=strict`][] is used, Node.js rejects callback-indicated
non-approved operations whether or not indicator events are enabled or the
channel has subscribers.

Messages are published asynchronously on the main thread because OpenSSL
indicators can originate from Workers or other threads. Only subscriptions on
the main thread receive messages. Delivery order relative to the originating
operation is not defined, and a message cannot be correlated with a particular
call or Worker.

One cryptographic operation can invoke the OpenSSL indicator more than once.
Matching pending invocations are coalesced and reflected in `count`, which does
not necessarily represent a number of cryptographic operations. At most 256
distinct messages are queued. Additional invocations are reported in `dropped`
on the first queued message. Queued messages do not keep the event loop active,
so this channel is best-effort diagnostics rather than an authoritative audit
log.

This channel observes the default OpenSSL library context used by Node.js. It
does not observe native addons or other code that uses another `OSSL_LIB_CTX`
or another copy of `libcrypto`. It is active with OpenSSL 3.4 and later and is
not available with BoringSSL. A provider configured to reject a check directly,
including a pedantic OpenSSL FIPS provider, can reject an operation without
emitting an indicator. Receiving or not receiving a message does not establish
that Node.js or a cryptographic operation is FIPS validated.

```mjs
import diagnosticsChannel from 'node:diagnostics_channel';

diagnosticsChannel.subscribe('crypto.fips.indicator', (message) => {
  console.error('Non-approved cryptographic operation', message);
});
```

##### Event: `'crypto.asymmetric.operation'`

<!-- YAML
added: v27.0.0-alpha.0.3.0
-->

* `api` {string} `'node'` for the `node:crypto` APIs or `'webcrypto'` for the
  Web Crypto API.
* `operation` {string} The name of the method that was called, for example
  `'sign'`, `'publicEncrypt'`, `'generateKeyPair'` or `'deriveBits'`.
* `algorithm` {string} For `'node'`, the [`keyObject.asymmetricKeyType`][] of
  the key, for example `'rsa'`, `'ec'` or `'ml-dsa-65'`. For `'webcrypto'`, the
  Web Crypto algorithm name, for example `'RSA-OAEP'`, `'ECDSA'` or
  `'ML-KEM-768'`.
* `details` {Object} The parameters of the key. For `'node'`, an object in the
  form of [`keyObject.asymmetricKeyDetails`][], for example
  `{ namedCurve: 'prime256v1' }` or
  `{ modulusLength: 2048, publicExponent: 65537n }`. For `'webcrypto'`, an
  object in the form of [`cryptoKey.algorithm`][], for example
  `{ name: 'ECDSA', namedCurve: 'P-256' }`. For key generation, these are the
  parameters of the generated key, including values that the crypto library
  chose, such as the default `divisorLength` of a DSA key. Each message has its
  own copy of the object.
* `stack` {string|undefined} For asynchronous methods, the stack trace of the
  call to the method, in the format of [`error.stack`][]. `undefined` for
  synchronous methods, which publish while the caller is still on the stack.

Emitted when an operation that uses or generates an asymmetric key succeeds.
The message identifies the algorithm only. It never includes the key, the key
material, the input data or the result.

The following methods publish to this channel:

* `node:crypto`: [`crypto.sign()`][], [`crypto.verify()`][],
  [`sign.sign()`][], [`verify.verify()`][], [`crypto.publicEncrypt()`][],
  [`crypto.privateDecrypt()`][], [`crypto.privateEncrypt()`][],
  [`crypto.publicDecrypt()`][], [`crypto.diffieHellman()`][],
  [`crypto.encapsulate()`][], [`crypto.decapsulate()`][],
  [`crypto.generateKeyPair()`][], [`crypto.generateKeyPairSync()`][], and the
  `generateKeys()` and `computeSecret()` methods of `DiffieHellman`,
  `DiffieHellmanGroup` and `ECDH` objects.
* Web Crypto: `subtle.generateKey()` for key pairs, and `subtle.sign()`,
  `subtle.verify()`, `subtle.encrypt()`, `subtle.decrypt()`,
  `subtle.wrapKey()`, `subtle.unwrapKey()`, `subtle.deriveBits()`,
  `subtle.deriveKey()`, `subtle.encapsulateBits()`,
  `subtle.encapsulateKey()`, `subtle.decapsulateBits()` and
  `subtle.decapsulateKey()` when they are called with an asymmetric key.

Operations with secret keys, such as AES encryption, HMAC and HKDF, and hash
functions are not published.

A synchronous method publishes the message before it returns, so a subscriber
can capture a stack trace that leads to the caller. An asynchronous method,
including every Web Crypto method, captures the stack trace of the call when
the channel has subscribers, and publishes the message with it when the
operation succeeds, before the callback is called or the promise is fulfilled.
Because the operation has already run, a subscriber cannot use the message to
prevent it. The message is created only if the channel has subscribers when the
method is called, and goes to the subscribers present when the operation
completes, in completion order. Operations that never complete are not
published.

```mjs
import diagnosticsChannel from 'node:diagnostics_channel';

diagnosticsChannel.subscribe('crypto.asymmetric.operation', (message) => {
  const { api, operation, algorithm } = message;
  console.log(api, operation, algorithm);
  console.log(message.stack ?? new Error().stack);
});
```

```cjs
const diagnosticsChannel = require('node:diagnostics_channel');

diagnosticsChannel.subscribe('crypto.asymmetric.operation', (message) => {
  const { api, operation, algorithm } = message;
  console.log(api, operation, algorithm);
  console.log(message.stack ?? new Error().stack);
});
```

#### HTTP

> Stability: 1 - Experimental

##### Event: `'http.client.request.created'`

* `request` {http.ClientRequest}

Emitted when client creates a request object.
Unlike `http.client.request.start`, this event is emitted before the request has been sent.

##### Event: `'http.client.request.start'`

* `request` {http.ClientRequest}

Emitted when client starts a request.

##### Event: `'http.client.request.bodyChunkSent'`

* `request` {http.ClientRequest}
* `chunk` {Buffer|string|Uint8Array}
* `encoding` {string|null|undefined}

Emitted when a non-empty chunk is passed to [`request.write()`][] or
[`request.end()`][]. The chunk is the value the caller passed, before it is
written to the socket.

Node.js publishes `Buffer` and `Uint8Array` chunks without copying them.
Subscribers must treat `chunk` as read-only. Modifying a mutable chunk in place
can change the bytes sent to the server.

Code running in the same process can subscribe by channel name and receive
request body data, which may contain credentials or other sensitive information.
Subscribers should avoid logging or exporting sensitive body data.

##### Event: `'http.client.request.bodySent'`

* `request` {http.ClientRequest}

Emitted when `request.end()` is called on a client request that has
written at least one non-empty body chunk. The body may still be buffered and
not yet written to the socket. Requests without a body, such as most `GET`
requests, do not emit this event.

##### Event: `'http.client.request.error'`

* `request` {http.ClientRequest}
* `error` {Error}

Emitted when an error occurs during a client request.

##### Event: `'http.client.response.bodyChunkReceived'`

* `request` {http.ClientRequest}
* `response` {http.IncomingMessage}
* `chunk` {Buffer|Uint8Array}

Emitted when raw bytes of a client response body chunk are received.

Node.js publishes the mutable chunk without copying it before passing it to the
response stream. Subscribers must treat `chunk` as read-only. Modifying it in
place can change the bytes the application reads.

Code running in the same process can subscribe by channel name and receive
response body data, which may contain sensitive information. Subscribers should
avoid logging or exporting sensitive body data.

##### Event: `'http.client.response.finish'`

* `request` {http.ClientRequest}
* `response` {http.IncomingMessage}

Emitted when client receives a response.

##### Event: `'http.server.request.start'`

* `request` {http.IncomingMessage}
* `response` {http.ServerResponse}
* `socket` {net.Socket}
* `server` {http.Server}

Emitted when server receives a request.

##### Event: `'http.server.response.created'`

* `request` {http.IncomingMessage}
* `response` {http.ServerResponse}

Emitted when server creates a response.
The event is emitted before the response is sent.

##### Event: `'http.server.response.finish'`

* `request` {http.IncomingMessage}
* `response` {http.ServerResponse}
* `socket` {net.Socket}
* `server` {http.Server}

Emitted when server sends a response.

#### HTTP/2

> Stability: 1 - Experimental

##### Event: `'http2.client.request.headers'`

* `headers` {HTTP/2 Headers Object | string\[]}
* `session` {http2.ClientHttp2Session}

Emitted when `ClientHttp2Session#request()` is called, before the request
headers are validated and serialized. The `headers` object is a copy of the
one passed to `request()` by the caller (or a newly created object when no
headers were passed), and it can be mutated in place to add or modify request
headers before they are sent. Mutating it does not affect the headers
object passed by the caller. This allows subscribers such as tracing
instrumentation to inject context headers (e.g. `traceparent`) into outgoing
HTTP/2 requests.
Headers injected this way are subject to the same validation as headers
passed directly to `request()`. To take effect, headers must be mutated in
place. Unlike `'http2.client.stream.created'`, which is published after
the request headers have been serialized, mutations made by subscribers to
this channel affect the headers that are sent.

##### Event: `'http2.client.stream.created'`

* `stream` {ClientHttp2Stream}
* `headers` {HTTP/2 Headers Object}

Emitted when a stream is created on the client.

##### Event: `'http2.client.stream.start'`

* `stream` {ClientHttp2Stream}
* `headers` {HTTP/2 Headers Object}

Emitted when a stream is started on the client.

##### Event: `'http2.client.stream.error'`

* `stream` {ClientHttp2Stream}
* `error` {Error}

Emitted when an error occurs during the processing of a stream on the client.

##### Event: `'http2.client.stream.finish'`

* `stream` {ClientHttp2Stream}
* `headers` {HTTP/2 Headers Object}
* `flags` {number}

Emitted when a stream is received on the client.

##### Event: `'http2.client.stream.bodyChunkSent'`

* `stream` {ClientHttp2Stream}
* `writev` {boolean}
* `data` {Buffer | string | Buffer\[] | Object\[]}
  * `chunk` {Buffer|string}
  * `encoding` {string}
* `encoding` {string}

Emitted when a chunk of the client stream body is being sent.

##### Event: `'http2.client.stream.bodySent'`

* `stream` {ClientHttp2Stream}

Emitted after the client stream body has been fully sent.

##### Event: `'http2.client.stream.close'`

* `stream` {ClientHttp2Stream}

Emitted when a stream is closed on the client. The HTTP/2 error code used when
closing the stream can be retrieved using the `stream.rstCode` property.

##### Event: `'http2.server.stream.created'`

* `stream` {ServerHttp2Stream}
* `headers` {HTTP/2 Headers Object}

Emitted when a stream is created on the server.

##### Event: `'http2.server.stream.start'`

* `stream` {ServerHttp2Stream}
* `headers` {HTTP/2 Headers Object}

Emitted when a stream is started on the server.

##### Event: `'http2.server.stream.error'`

* `stream` {ServerHttp2Stream}
* `error` {Error}

Emitted when an error occurs during the processing of a stream on the server.

##### Event: `'http2.server.stream.finish'`

* `stream` {ServerHttp2Stream}
* `headers` {HTTP/2 Headers Object}
* `flags` {number}

Emitted when a stream is sent on the server.

##### Event: `'http2.server.stream.close'`

* `stream` {ServerHttp2Stream}

Emitted when a stream is closed on the server. The HTTP/2 error code used when
closing the stream can be retrieved using the `stream.rstCode` property.

#### Modules

> Stability: 1 - Experimental

##### Event: `'tracing:module.require:start'`

* `event` {Object} containing the following properties
  * `id` Argument passed to `require()`. Module name.
  * `parentFilename` Name of the module that attempted to require(id).

Emitted when `require()` is executed. See [`start` event][].

##### Event: `'tracing:module.require:end'`

* `event` {Object} containing the following properties
  * `id` Argument passed to `require()`. Module name.
  * `parentFilename` Name of the module that attempted to require(id).

Emitted when a `require()` call returns. See [`end` event][].

##### Event: `'tracing:module.require:error'`

* `event` {Object} containing the following properties
  * `id` Argument passed to `require()`. Module name.
  * `parentFilename` Name of the module that attempted to require(id).
* `error` {Error}

Emitted when a `require()` throws an error. See [`error` event][].

##### Event: `'tracing:module.import:asyncStart'`

* `event` {Object} containing the following properties
  * `id` Argument passed to `import()`. Module name.
  * `parentURL` URL object of the module that attempted to import(id).

Emitted when `import()` is invoked. See [`asyncStart` event][].

##### Event: `'tracing:module.import:asyncEnd'`

* `event` {Object} containing the following properties
  * `id` Argument passed to `import()`. Module name.
  * `parentURL` URL object of the module that attempted to import(id).

Emitted when `import()` has completed. See [`asyncEnd` event][].

##### Event: `'tracing:module.import:error'`

* `event` {Object} containing the following properties
  * `id` Argument passed to `import()`. Module name.
  * `parentURL` URL object of the module that attempted to import(id).
* `error` {Error}

Emitted when a `import()` throws an error. See [`error` event][].

#### NET

> Stability: 1 - Experimental

##### Event: `'net.client.socket'`

* `socket` {net.Socket|tls.TLSSocket}

Emitted when a new TCP or pipe client socket connection is created.

##### Event: `'net.server.socket'`

* `socket` {net.Socket}

Emitted when a new TCP or pipe connection is received.

##### Event: `'tracing:net.server.listen:asyncStart'`

* `server` {net.Server}
* `options` {Object}

Emitted when [`net.Server.listen()`][] is invoked, before the port or pipe is actually setup.

##### Event: `'tracing:net.server.listen:asyncEnd'`

* `server` {net.Server}

Emitted when [`net.Server.listen()`][] has completed and thus the server is ready to accept connection.

##### Event: `'tracing:net.server.listen:error'`

* `server` {net.Server}
* `error` {Error}

Emitted when [`net.Server.listen()`][] is returning an error.

#### TLS

<!-- YAML
added: v27.0.0-alpha.0.3.0
-->

> Stability: 1 - Experimental

##### Event: `'tls.client.handshake'`

* `socket` {tls.TLSSocket}

Emitted when a TLS client completes the TLS handshake, before the [`'secure'`][]
and [`'secureConnect'`][] events. The socket's getters, such as
[`tlsSocket.getProtocol()`][], [`tlsSocket.getCipher()`][] and
[`tlsSocket.isSessionReused()`][], already report the results of the handshake.
The server certificate has not been verified yet, so `socket.authorized` is
always `false` at this point.

A subscriber can reject the connection by calling
[`socket.destroy(error)`][`socket.destroy()`]. The `'secure'` and
`'secureConnect'` events are then not emitted, and `error` is emitted as an
`'error'` event on the socket.

```mjs
import diagnosticsChannel from 'node:diagnostics_channel';

diagnosticsChannel.subscribe('tls.client.handshake', ({ socket }) => {
  if (socket.getProtocol() !== 'TLSv1.3')
    socket.destroy(new Error('TLSv1.3 is required'));
});
```

```cjs
const diagnosticsChannel = require('node:diagnostics_channel');

diagnosticsChannel.subscribe('tls.client.handshake', ({ socket }) => {
  if (socket.getProtocol() !== 'TLSv1.3')
    socket.destroy(new Error('TLSv1.3 is required'));
});
```

##### Event: `'tls.server.handshake'`

* `socket` {tls.TLSSocket}

Emitted when a TLS server completes the TLS handshake with a client, before the
[`'secure'`][] event and the server's [`'secureConnection'`][] event. The
client certificate, if one was requested, has not been verified yet.

A subscriber can reject the connection by calling
[`socket.destroy(error)`][`socket.destroy()`]. The connection is then not
passed to the `'secureConnection'` event, and `error` is emitted as a
[`'tlsClientError'`][] event on the server.

##### Event: `'tls.client.handshake.error'`

* `socket` {tls.TLSSocket}
* `error` {Error}

Emitted when the TLS handshake of a TLS client fails, for example because the
peers have no protocol version, cipher suite or group in common, or because
the server sent a TLS alert. It is not emitted when the connection closes
before the handshake completes without a TLS error.

##### Event: `'tls.server.handshake.error'`

* `socket` {tls.TLSSocket}
* `error` {Error}

Emitted when the TLS handshake of a TLS server with a client fails, either with
a TLS error or because the [`handshakeTimeout`][] expired. The `error` is also
emitted as a [`'tlsClientError'`][] event on the server. It is not emitted when
the connection closes before the handshake completes without a TLS error.

##### Event: `'tls.secureContext.created'`

* `minVersion` {string|undefined} The minimum TLS protocol version, for example
  `'TLSv1.2'`, or `undefined` if the context does not set one.
* `maxVersion` {string|undefined} The maximum TLS protocol version, for example
  `'TLSv1.3'`, or `undefined` if the context does not set one.
* `ciphers` {string} The cipher suite specification used for the context.
* `ecdhCurve` {string} The curves or TLS groups used for the context, or
  `'auto'` for the OpenSSL default list.
* `sigalgs` {string|undefined} The signature algorithms used for the context,
  or `undefined` for the OpenSSL default list.

Emitted when [`tls.createSecureContext()`][] creates a context, including the
contexts that TLS servers and clients create from their options. Defaults such
as [`tls.DEFAULT_ECDH_CURVE`][] are resolved to the values in effect when the
context was created. It is not emitted when the options are invalid. The
message does not include the context itself or any key material.

#### UDP

> Stability: 1 - Experimental

##### Event: `'udp.socket'`

* `socket` {dgram.Socket}

Emitted when a new UDP socket is created.

#### Process

> Stability: 1 - Experimental

<!-- YAML
added: v16.18.0
-->

##### Event: `'child_process'`

* `process` {ChildProcess}

Emitted when a new process is created.

`tracing:child_process.spawn:start`

* `process` {ChildProcess}
* `options` {Object}

Emitted when [`child_process.spawn()`][] is invoked, before the process is
actually spawned.

`tracing:child_process.spawn:end`

* `process` {ChildProcess}

Emitted when [`child_process.spawn()`][] has completed successfully and the
process has been created.

`tracing:child_process.spawn:error`

* `process` {ChildProcess}
* `error` {Error}

Emitted when [`child_process.spawn()`][] encounters an error.

##### Event: `'process.execve'`

* `execPath` {string}
* `args` {string\[]}
* `env` {string\[]}

Emitted when [`process.execve()`][] is invoked.

#### Test Runner

<!-- YAML
added:
 - v26.1.0
 - v24.16.0
-->

See [Test instrumentation and OpenTelemetry][] for details.

#### Web Locks

> Stability: 1 - Experimental

<!-- YAML
added:
 - v25.9.0
 - v24.15.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68619
    description: All events of a request now have the same message, with the new
                 property `outcome`. The channel `'locks.request.queue'` was
                 added. Stores that are bound to `'locks.request.start'` are now
                 set for the request.
-->

These channels are emitted for each [`locks.request()`][] call. See
[`worker_threads.locks`][] for details on Web Locks. No events are emitted for a
call that is rejected because its arguments are not valid or its signal is
already aborted.

All of the events of a request have the same message object, which can be used to
relate them to each other. For example, this measures how long requests wait:

```mjs
import { subscribe } from 'node:diagnostics_channel';

const startTimes = new WeakMap();

subscribe('locks.request.start', (request) => {
  startTimes.set(request, performance.now());
});
subscribe('locks.request.grant', (request) => {
  const waited = performance.now() - startTimes.get(request);
  console.log(`Waited ${waited} ms for ${request.name}`);
});
```

```cjs
const { subscribe } = require('node:diagnostics_channel');

const startTimes = new WeakMap();

subscribe('locks.request.start', (request) => {
  startTimes.set(request, performance.now());
});
subscribe('locks.request.grant', (request) => {
  const waited = performance.now() - startTimes.get(request);
  console.log(`Waited ${waited} ms for ${request.name}`);
});
```

The message has these properties:

* `name` {string} The name of the requested lock resource.
* `mode` {string} The lock mode: `'exclusive'` or `'shared'`.
* `steal` {boolean} Whether the request uses steal semantics.
* `ifAvailable` {boolean} Whether the request uses ifAvailable semantics.
* `outcome` {string|undefined} How the request ended. It is `undefined` until the
  `'locks.request.end'` event:
  * `'fulfilled'`: The callback has completed.
  * `'rejected'`: The callback threw an error or returned a promise that was
    rejected.
  * `'aborted'`: The signal was aborted before the callback was called.
  * `'stolen'`: Another request has stolen the lock.
  * `'unavailable'`: The lock was not available and `ifAvailable` is `true`. The
    callback has completed or failed.
* `error` {any} What the promise of the request is rejected with, if it is. It is
  `undefined` until the `'locks.request.end'` event.

A channel only gets the events of its own thread. Use [`locks.query()`][] to find
out which thread holds a lock that a request waits for.

##### Event: `'locks.request.start'`

Emitted when a lock is requested. Stores that are bound to this channel with
[`channel.bindStore(store)`][] are set for the request, including its callback
and its other events, even if the callback is called much later.

##### Event: `'locks.request.queue'`

<!-- YAML
added: REPLACEME
-->

Emitted if the lock is not available, and the request has to wait for it.

##### Event: `'locks.request.grant'`

Emitted when the lock is granted and the callback is about to run.

##### Event: `'locks.request.miss'`

Emitted when `ifAvailable` is `true` and the lock is not immediately available.
The callback is about to be called with `null` instead of a `Lock` object.

##### Event: `'locks.request.end'`

Emitted when a lock request has finished. This is always the last event of a
request.

If the `outcome` is `'stolen'`, the lock is no longer held, but the callback can
still be running. If the lock is stolen before the callback is called, there is
no `'locks.request.grant'` event, although the callback is still called.

#### Worker Thread

> Stability: 1 - Experimental

<!-- YAML
added: v16.18.0
-->

##### Event: `'worker_threads'`

* `worker` {Worker}

Emitted when a new thread is created.

##### Event: `'worker_threads.main.registry'`

* `threadIds` {number\[]} A snapshot of the registered worker thread IDs.

Emitted only on the main thread whenever the worker thread registry changes,
including workers created by other workers. Each event contains a snapshot of
the registered worker thread IDs. The main thread's ID (`0`) is not included.

The registry tracks workers through their internal messaging ports. Registration
can occur before a worker is online. Removal occurs when the parent thread
processes the worker's exit and can be delayed if the parent thread is blocked.
Consequently, a snapshot does not guarantee that every listed worker is ready or
still running.

#### SQLite

<!-- YAML
added:
  - v26.8.0
  - v24.22.0
-->

> Stability: 1 - Experimental

##### Event: `'sqlite.db.query'`

* `sql` {string} The expanded SQL with bound parameter values substituted.
  If expansion fails, the source SQL with unsubstituted placeholders is used
  instead.
* `database` {Database} The [`Database`][] instance that executed the
  statement.
* `duration` {number} SQLite's internal estimate of the statement run time in
  nanoseconds. This reflects C-layer execution time only and does not include
  JavaScript binding overhead such as argument marshaling or result-row
  construction.

Emitted after a SQL statement finishes executing against a [`Database`][]
instance. This is a **profiling** event: it fires once per statement upon
completion and reports an estimated duration from SQLite's internal profiler.
It is not a distributed-tracing span. There is no corresponding start event,
no async context propagation, and no parent-span linkage. If you need
OpenTelemetry-compatible spans or async context propagation, wrap your SQLite
calls with a [`TracingChannel`][] at the JavaScript layer instead.

Publishing is zero-overhead when there are no subscribers.

No event is emitted for a statement that is abandoned mid-iteration and later
finalized, either explicitly through [`statement.close()`][] or when the
statement is garbage collected. Subscribers must not close the database or the
statement, since both are still in use while the event is being delivered; see
[`database.close()`][] and [`statement.close()`][].

#### libuv Thread Pool

<!-- YAML
added: v27.0.0-alpha.0.2.0
-->

> Stability: 1 - Experimental

##### Event: `'uv.threadpool.work.<type>'`

Each kind of work submitted to the [libuv thread pool][] has a separate channel
named by appending its `type` to `'uv.threadpool.work.'`.

Supported values for `<type>` are:

* `'crypto'`

* `'fs.cp'`

* `'fs.readfile'`

* `'fs.writefile'`

* `'glob'`

* `'histogram.qrde'`

* `'node_api'`

* `'readdir_recursive'`

* `'node_sqlite3.BackupJob'`

* `'zlib'`

Messages contain:

* `enqueued` {number} When the work was submitted to the pool.

* `started` {number|null} When execution started, or `null` if cancelled.

* `ended` {number|null} When execution ended, or `null` if cancelled.

Emitted after the work finishes and before its completion callback. Timestamps
use the [`performance.now()`][] timeline. `started - enqueued` is queue time;
`ended - started` is execution time.

[BoundedChannel Channels]: #boundedchannel-channels
[Test instrumentation and OpenTelemetry]: test.md#test-instrumentation-and-opentelemetry
[TracingChannel Channels]: #tracingchannel-channels
[`'secure'`]: tls.md#event-secure
[`'secureConnect'`]: tls.md#event-secureconnect
[`'secureConnection'`]: tls.md#event-secureconnection
[`'tlsClientError'`]: tls.md#event-tlsclienterror
[`'uncaughtException'`]: process.md#event-uncaughtexception
[`--enable-fips-indicator-events`]: cli.md#--enable-fips-indicator-events
[`--force-fips=strict`]: cli.md#--force-fipsmode
[`BoundedChannel`]: #class-boundedchannel
[`Database`]: sqlite.md#class-database
[`TracingChannel`]: #class-tracingchannel
[`asyncEnd` event]: #asyncendevent
[`asyncStart` event]: #asyncstartevent
[`boundedChannel.withScope(context)`]: #boundedchannelwithscopecontext
[`channel.bindStore(store)`]: #channelbindstorestore-transform
[`channel.runStores(context, ...)`]: #channelrunstorescontext-fn-thisarg-args
[`channel.subscribe(onMessage)`]: #channelsubscribeonmessage
[`channel.unsubscribe(onMessage)`]: #channelunsubscribeonmessage
[`channel.withStoreScope(data)`]: #channelwithstorescopedata
[`child_process.spawn()`]: child_process.md#child_processspawncommand-args-options
[`crypto.decapsulate()`]: crypto.md#cryptodecapsulatekey-ciphertext-callback
[`crypto.diffieHellman()`]: crypto.md#cryptodiffiehellmanoptions-callback
[`crypto.encapsulate()`]: crypto.md#cryptoencapsulatekey-callback
[`crypto.generateKeyPair()`]: crypto.md#cryptogeneratekeypairtype-options-callback
[`crypto.generateKeyPairSync()`]: crypto.md#cryptogeneratekeypairsynctype-options
[`crypto.privateDecrypt()`]: crypto.md#cryptoprivatedecryptprivatekey-buffer
[`crypto.privateEncrypt()`]: crypto.md#cryptoprivateencryptprivatekey-buffer
[`crypto.publicDecrypt()`]: crypto.md#cryptopublicdecryptkey-buffer
[`crypto.publicEncrypt()`]: crypto.md#cryptopublicencryptkey-buffer
[`crypto.sign()`]: crypto.md#cryptosignalgorithm-data-key-callback
[`crypto.verify()`]: crypto.md#cryptoverifyalgorithm-data-key-signature-callback
[`cryptoKey.algorithm`]: webcrypto.md#cryptokeyalgorithm
[`database.close()`]: sqlite.md#databaseclose
[`diagnostics_channel.bypass()`]: #diagnostics_channelbypasskey-fn-thisarg-args
[`diagnostics_channel.channel(name)`]: #diagnostics_channelchannelname
[`diagnostics_channel.subscribe(name, onMessage)`]: #diagnostics_channelsubscribename-onmessage
[`diagnostics_channel.tracingChannel()`]: #diagnostics_channeltracingchannelnameorchannels
[`end` event]: #endevent
[`error.stack`]: errors.md#errorstack
[`error` event]: #errorevent
[`handshakeTimeout`]: tls.md#tlscreateserveroptions-secureconnectionlistener
[`keyObject.asymmetricKeyDetails`]: crypto.md#keyobjectasymmetrickeydetails
[`keyObject.asymmetricKeyType`]: crypto.md#keyobjectasymmetrickeytype
[`locks.query()`]: worker_threads.md#locksquery
[`locks.request()`]: worker_threads.md#locksrequestname-options-callback
[`net.Server.listen()`]: net.md#serverlisten
[`performance.now()`]: perf_hooks.md#performancenow
[`process.execve()`]: process.md#processexecvefile-args-env
[`request.end()`]: http.md#requestenddata-encoding-callback
[`request.write()`]: http.md#requestwritechunk-encoding-callback
[`sign.sign()`]: crypto.md#signsignprivatekey-outputencoding
[`socket.destroy()`]: net.md#socketdestroyerror
[`start` event]: #startevent
[`statement.close()`]: sqlite.md#statementclose
[`tls.DEFAULT_ECDH_CURVE`]: tls.md#tlsdefault_ecdh_curve
[`tls.createSecureContext()`]: tls.md#tlscreatesecurecontextoptions
[`tlsSocket.getCipher()`]: tls.md#tlssocketgetcipher
[`tlsSocket.getProtocol()`]: tls.md#tlssocketgetprotocol
[`tlsSocket.isSessionReused()`]: tls.md#tlssocketissessionreused
[`verify.verify()`]: crypto.md#verifyverifykey-signature-signatureencoding
[`worker_threads.locks`]: worker_threads.md#worker_threadslocks
[context loss]: async_context.md#troubleshooting-context-loss
[libuv thread pool]: https://docs.libuv.org/en/v1.x/threadpool.html
[thenable object]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/Promise#thenables
