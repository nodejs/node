# Global objects

<!--introduced_in=v0.10.0-->

<!-- type=misc -->

> Stability: 2 - Stable

These objects are available in all modules.

The following variables may appear to be global but are not. They exist only in
the scope of [CommonJS modules][]:

* [`__dirname`][]
* [`__filename`][]
* [`exports`][]
* [`module`][]
* [`require()`][]

The objects listed here are specific to Node.js. There are [built-in objects][]
that are part of the JavaScript language itself, which are also globally
accessible.

## `__dirname`

This variable may appear to be global but is not. See [`__dirname`][].

## `__filename`

This variable may appear to be global but is not. See [`__filename`][].

## Class: `AbortController`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
changes:
  - version: v15.4.0
    pr-url: https://github.com/nodejs/node/pull/35949
    description: No longer experimental.
-->

A utility class used to signal cancelation in selected `Promise`-based APIs.
The API is based on the Web API {AbortController}.

```js
const ac = new AbortController();

ac.signal.addEventListener('abort', () => console.log('Aborted!'),
                           { once: true });

ac.abort();

console.log(ac.signal.aborted);  // Prints true
```

### `abortController.abort([reason])`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
changes:
  - version:
      - v17.2.0
      - v16.14.0
    pr-url: https://github.com/nodejs/node/pull/40807
    description: Added the new optional reason argument.
-->

* `reason` {any} An optional reason, retrievable on the `AbortSignal`'s
  `reason` property.
* Returns: {undefined}

Triggers the abort signal, causing the `abortController.signal` to emit
the `'abort'` event.

### `abortController.signal`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
-->

* Type: {AbortSignal}

## Class: `AbortSignal`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
-->

* Extends: {EventTarget}

The `AbortSignal` is used to notify observers when the
`abortController.abort()` method is called.

### Static method: `AbortSignal.abort([reason])`

<!-- YAML
added:
  - v15.12.0
  - v14.17.0
changes:
  - version:
      - v17.2.0
      - v16.14.0
    pr-url: https://github.com/nodejs/node/pull/40807
    description: Added the new optional reason argument.
-->

* `reason` {any}
* Returns: {AbortSignal}

Returns a new already aborted `AbortSignal`.

### Static method: `AbortSignal.timeout(delay)`

<!-- YAML
added:
  - v17.3.0
  - v16.14.0
-->

* `delay` {number} The number of milliseconds to wait before triggering
  the AbortSignal.
* Returns: {AbortSignal}

Returns a new `AbortSignal` which will be aborted in `delay` milliseconds.

### Static method: `AbortSignal.any(signals)`

<!-- YAML
added:
  - v20.3.0
  - v18.17.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/67920
    description: Objects that implement `aborted`, `reason`,
                 `addEventListener()` and `removeEventListener()` like an
                 `AbortSignal`, such as `AbortSignal` polyfills, are accepted.
-->

* `signals` {Iterable} An iterable of {AbortSignal}s from which to compose a new
  {AbortSignal}.
* Returns: {AbortSignal}

Returns a new `AbortSignal` which will be aborted if any of the provided
signals are aborted. Its [`abortSignal.reason`][] will be set to whichever
one of the `signals` caused it to be aborted.

`signals` can also contain objects that are not `AbortSignal`s but implement
its `aborted` and `reason` properties and its `addEventListener()` and
`removeEventListener()` methods, such as `AbortSignal` polyfills. These are
followed by adding an `'abort'` event listener, which is removed once the
returned signal is aborted or garbage collected.

### Event: `'abort'`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
-->

The `'abort'` event is emitted when the `abortController.abort()` method
is called. The callback is invoked with a single object argument with a
single `type` property set to `'abort'`:

```js
const ac = new AbortController();

// Use either the onabort property...
ac.signal.onabort = () => console.log('aborted!');

// Or the EventTarget API...
ac.signal.addEventListener('abort', (event) => {
  console.log(event.type);  // Prints 'abort'
}, { once: true });

ac.abort();
```

The `AbortController` with which the `AbortSignal` is associated will only
ever trigger the `'abort'` event once. We recommended that code check
that the `abortSignal.aborted` attribute is `false` before adding an `'abort'`
event listener.

Any event listeners attached to the `AbortSignal` should use the
`{ once: true }` option (or, if using the `EventEmitter` APIs to attach a
listener, use the `once()` method) to ensure that the event listener is
removed as soon as the `'abort'` event is handled. Failure to do so may
result in memory leaks.

### `abortSignal.aborted`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
-->

* Type: {boolean}

True after the `AbortController` has been aborted.

### `abortSignal.onabort`

<!-- YAML
added:
  - v15.0.0
  - v14.17.0
-->

* Type: {Function}

An optional callback function that may be set by user code to be notified
when the `abortController.abort()` function has been called.

### `abortSignal.reason`

<!-- YAML
added:
  - v17.2.0
  - v16.14.0
-->

* Type: {any}

An optional reason specified when the `AbortSignal` was triggered.

```js
const ac = new AbortController();
ac.abort(new Error('boom!'));
console.log(ac.signal.reason);  // Error: boom!
```

### `abortSignal.throwIfAborted()`

<!-- YAML
added:
  - v17.3.0
  - v16.17.0
-->

* Returns: {undefined}

If `abortSignal.aborted` is `true`, throws `abortSignal.reason`.

## `atob(data)`

<!-- YAML
added: v16.0.0
-->

> Stability: 3 - Legacy. Use `Buffer.from(data, 'base64')` instead.

Global alias for [`buffer.atob()`][].

An automated migration is available ([source](https://github.com/nodejs/userland-migrations/tree/main/recipes/buffer-atob-btoa)):

```bash
npx codemod@latest @nodejs/buffer-atob-btoa
```

## Class: `Blob`

<!-- YAML
added: v18.0.0
-->

See {Blob}.

## Class: `BroadcastChannel`

<!-- YAML
added: v18.0.0
-->

See {BroadcastChannel}.

## `btoa(data)`

<!-- YAML
added: v16.0.0
-->

> Stability: 3 - Legacy. Use `buf.toString('base64')` instead.

Global alias for [`buffer.btoa()`][].

An automated migration is available ([source](https://github.com/nodejs/userland-migrations/tree/main/recipes/buffer-atob-btoa)):

```bash
npx codemod@latest @nodejs/buffer-atob-btoa
```

## Class: `Buffer`

<!-- YAML
added: v0.1.103
-->

* Type: {Function}

Used to handle binary data. See the [buffer section][].

## Class: `ByteLengthQueuingStrategy`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`ByteLengthQueuingStrategy`][].

## `clearImmediate(immediateObject)`

<!-- YAML
added: v0.9.1
-->

[`clearImmediate`][] is described in the [timers][] section.

## `clearInterval(intervalObject)`

<!-- YAML
added: v0.0.1
-->

[`clearInterval`][] is described in the [timers][] section.

## `clearTimeout(timeoutObject)`

<!-- YAML
added: v0.0.1
-->

[`clearTimeout`][] is described in the [timers][] section.

## Class: `CloseEvent`

<!-- YAML
added: v23.0.0
changes:
  - version: v27.0.0-alpha.0.0.0
    pr-url: https://github.com/nodejs/node/pull/65284
    description: No longer disableable with the `--no-experimental-websocket` CLI flag.
-->

A browser-compatible implementation of {CloseEvent}.

## Class: `CompressionStream`

<!-- YAML
added: v18.0.0
changes:
 - version:
   - v24.7.0
   - v22.20.0
   pr-url: https://github.com/nodejs/node/pull/59464
   description: format now accepts `brotli` value.
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`CompressionStream`][].

## `console`

<!-- YAML
added: v0.1.100
-->

* Type: {Object}

Used to print to stdout and stderr. See the [`console`][] section.

## Class: `CountQueuingStrategy`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`CountQueuingStrategy`][].

## Class: `Crypto`

<!-- YAML
added:
  - v17.6.0
  - v16.15.0
changes:
  - version: v23.0.0
    pr-url: https://github.com/nodejs/node/pull/52564
    description: No longer experimental.
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/42083
    description: No longer behind `--experimental-global-webcrypto` CLI flag.
-->

A browser-compatible implementation of {Crypto}. This global is available
only if the Node.js binary was compiled with including support for the
`node:crypto` module.

## `crypto`

<!-- YAML
added:
  - v17.6.0
  - v16.15.0
changes:
  - version: v23.0.0
    pr-url: https://github.com/nodejs/node/pull/52564
    description: No longer experimental.
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/42083
    description: No longer behind `--experimental-global-webcrypto` CLI flag.
-->

* Type: {Crypto}

A browser-compatible implementation of the [Web Crypto API][].

## Class: `CryptoKey`

<!-- YAML
added:
  - v17.6.0
  - v16.15.0
changes:
  - version: v23.0.0
    pr-url: https://github.com/nodejs/node/pull/52564
    description: No longer experimental.
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/42083
    description: No longer behind `--experimental-global-webcrypto` CLI flag.
-->

A browser-compatible implementation of {CryptoKey}. This global is available
only if the Node.js binary was compiled with including support for the
`node:crypto` module.

## Class: `CustomEvent`

<!-- YAML
added:
  - v18.7.0
  - v16.17.0
changes:
  - version: v23.0.0
    pr-url: https://github.com/nodejs/node/pull/52723
    description: No longer experimental.
  - version:
    - v22.1.0
    - v20.13.0
    pr-url: https://github.com/nodejs/node/pull/52618
    description: CustomEvent is now stable.
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44860
    description: No longer behind `--experimental-global-customevent` CLI flag.
-->

A browser-compatible implementation of {CustomEvent}.

## Class: `DecompressionStream`

<!-- YAML
added: v18.0.0
changes:
  - version:
    - v24.7.0
    - v22.20.0
    pr-url: https://github.com/nodejs/node/pull/59464
    description: format now accepts `brotli` value.
  - version:
    - v23.11.0
    - v22.15.0
    pr-url: https://github.com/nodejs/node/pull/57510
    description: Marking the API stable.
-->

A browser-compatible implementation of [`DecompressionStream`][].

## Class: `DOMException`

<!-- YAML
added: v17.0.0
-->

* Extends: {Error}

The WHATWG {DOMException} class.

### `new DOMException([message[, options]])`

<!-- YAML
added: v17.0.0
-->

* `message` {string} A description of the error.
* `options` {string|Object} The exception name or an options object.
  * `name` {string} The exception name.
  * `cause` {any} The underlying cause of the error.

### `domException.code`

<!-- YAML
added: v17.0.0
-->

* Type: {integer}

The legacy numeric code for the exception name, or `0` if it has no code.

<a id="errorevent"></a>

## Class: `ErrorEvent`

<!-- YAML
added: v25.0.0
-->

A browser-compatible implementation of {ErrorEvent}.

## Class: `Event`

<!-- YAML
added: v15.0.0
changes:
  - version: v15.4.0
    pr-url: https://github.com/nodejs/node/pull/35949
    description: No longer experimental.
-->

A browser-compatible implementation of the `Event` class. See
[`EventTarget` and `Event` API][] for more details.

## Class: `EventSource`

<!-- YAML
added:
  - v22.3.0
  - v20.18.0
-->

> Stability: 1 - Experimental. Enable this API with the [`--experimental-eventsource`][]
> CLI flag.

A browser-compatible implementation of {EventSource}.

## Class: `EventTarget`

<!-- YAML
added: v15.0.0
changes:
  - version: v15.4.0
    pr-url: https://github.com/nodejs/node/pull/35949
    description: No longer experimental.
-->

A browser-compatible implementation of the `EventTarget` class. See
[`EventTarget` and `Event` API][] for more details.

## `exports`

This variable may appear to be global but is not. See [`exports`][].

## `fetch`

<!-- YAML
added:
  - v17.5.0
  - v16.15.0
changes:
  - version:
    - v21.0.0
    pr-url: https://github.com/nodejs/node/pull/45684
    description: No longer experimental.
  - version: v18.0.0
    pr-url: https://github.com/nodejs/node/pull/41811
    description: No longer behind `--experimental-fetch` CLI flag.
-->

* Type: {Function}

A browser-compatible implementation of the [`fetch()`][] function.

```mjs
const res = await fetch('https://nodejs.org/api/documentation.json');
if (res.ok) {
  const data = await res.json();
  console.log(data);
}
```

The implementation is based upon [undici](https://undici.nodejs.org), an HTTP/1.1 client
written from scratch for Node.js. You can figure out which version of `undici` is bundled
in your Node.js process reading the `process.versions.undici` property.

### Custom dispatcher

You can use a custom dispatcher to dispatch requests passing it in fetch's options object.
The dispatcher must be compatible with `undici`'s
[`Dispatcher` class](https://undici.nodejs.org/api/Dispatcher).

```js
fetch(url, { dispatcher: new MyAgent() });
```

It is possible to change the global dispatcher in Node.js by installing `undici` and using
the `setGlobalDispatcher()` method. Calling this method will affect both `undici` and
Node.js.

```mjs
import { setGlobalDispatcher } from 'undici';
setGlobalDispatcher(new MyAgent());
```

### Related classes

The following globals are available to use with `fetch`:

* [`FormData`][]
* [`Headers`][]
* [`Request`][]
* [`Response`][]

## Class: `File`

<!-- YAML
added: v20.0.0
-->

See {File}.

## Class: `FileReader`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.1 - Active development. Enable this API with the
> [`--experimental-fileapi`][] CLI flag.

An implementation of {FileReader} from the [File API][]. `readAsArrayBuffer()`,
`readAsBinaryString()`, `readAsText()`, and `readAsDataURL()` read a {Blob}
asynchronously and report the result through `loadstart`, `progress`, `load`,
`abort`, `error`, and `loadend` events. `readyState` is `FileReader.EMPTY`
(`0`), `FileReader.LOADING` (`1`), or `FileReader.DONE` (`2`).

`FileReader` and `FileReaderSync` are not integrated with [`node:fs`][] or
[`node:vfs`][]. They read {Blob} and {File} objects only, and do not accept
paths, file descriptors, or {FileHandle} objects. A {File} is not tied to a
file on disk. To read a file through these APIs, first create a file-backed
{Blob} with [`fs.openAsBlob()`][]. To read a file without them, use
[`fsPromises.readFile()`][].

```js
const { openAsBlob } = require('node:fs');

(async () => {
  const blob = await openAsBlob(__filename);
  const reader = new FileReader();
  reader.onload = () => {
    if (typeof reader.result === 'string') console.log(reader.result.length);
  };
  reader.readAsText(blob);
})();
```

`readAsDataURL()` produces a base64 `data:` URL. When the blob's type is the
empty string, the URL has no media type (`data:;base64,...`). Chrome and
Firefox use `application/octet-stream` in that case. `#`, `?`, `%`, `,`, and
whitespace in a media type are percent-encoded so the result stays one URL that
[`fetch()`][] reads back to the blob's bytes.

`readAsText()` follows {TextDecoder} for the chosen encoding, including its
ICU requirement. Labels that the Encoding Standard maps to the replacement
encoding, such as `'iso-2022-kr'`, decode to U+FFFD when the input is not
empty.

```js
const reader = new FileReader();
reader.addEventListener('load', () => {
  console.log(reader.result); // Prints: hello
});
reader.readAsText(new Blob(['hello']));
```

## Class: `FileReaderSync`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.1 - Active development. Enable this API with the
> [`--experimental-fileapi`][] CLI flag.

An implementation of {FileReaderSync} from the [File API][]. The File API
exposes it only in dedicated and shared workers. Node.js also exposes it on
the main thread and in [`node:worker_threads`][] when this flag is enabled.

`readAsArrayBuffer()`, `readAsBinaryString()`, `readAsText()`, and
`readAsDataURL()` read a {Blob} synchronously, including file-backed blobs
returned by [`fs.openAsBlob()`][]. If the underlying file has been removed,
the error is `NotFoundError`. If the file has changed since the blob was
created, the error is `NotReadableError`.

```js
const text = new FileReaderSync().readAsText(new Blob(['hello']));
console.log(text); // Prints: hello
```

## Class: `FormData`

<!-- YAML
added:
  - v17.6.0
  - v16.15.0
changes:
  - version:
    - v21.0.0
    pr-url: https://github.com/nodejs/node/pull/45684
    description: No longer experimental.
  - version: v18.0.0
    pr-url: https://github.com/nodejs/node/pull/41811
    description: No longer behind `--experimental-fetch` CLI flag.
-->

A browser-compatible implementation of {FormData}.

## `global`

<!-- YAML
added: v0.1.27
-->

> Stability: 3 - Legacy. Use [`globalThis`][] instead.

* Type: {Object} The global namespace object.

In browsers, the top-level scope has traditionally been the global scope. This
means that `var something` will define a new global variable, except within
ECMAScript modules. In Node.js, this is different. The top-level scope is not
the global scope; `var something` inside a Node.js module will be local to that
module, regardless of whether it is a [CommonJS module][] or an
[ECMAScript module][].

## Class: `Headers`

<!-- YAML
added:
  - v17.5.0
  - v16.15.0
changes:
  - version:
    - v21.0.0
    pr-url: https://github.com/nodejs/node/pull/45684
    description: No longer experimental.
  - version: v18.0.0
    pr-url: https://github.com/nodejs/node/pull/41811
    description: No longer behind `--experimental-fetch` CLI flag.
-->

A browser-compatible implementation of {Headers}.

## `localStorage`

<!-- YAML
added: v22.4.0
changes:
  - version: v26.0.0
    pr-url: https://github.com/nodejs/node/pull/60351
    description: Accessing the `localStorage` global without providing
                 `--localstorage-file` now throws a `DOMException`, for
                 compliance with the Web Storage specification.
  - version: v25.0.0
    pr-url: https://github.com/nodejs/node/pull/57666
    description: When webstorage is enabled and `--localstorage-file` is not
                 provided, accessing the `localStorage` global now returns an
                 empty object.
  - version: v25.0.0
    pr-url: https://github.com/nodejs/node/pull/57666
    description: This API is no longer behind `--experimental-webstorage` runtime flag.
-->

> Stability: 1.2 - Release candidate. Disable this API with [`--no-experimental-webstorage`][].

* Type: {Storage}

A browser-compatible implementation of [`localStorage`][]. Data is stored
unencrypted in the file specified by the [`--localstorage-file`][] CLI flag.
The maximum amount of data that can be stored is 10 MB.
Any modification of this data outside of the Web Storage API is not supported.
`localStorage` data is not stored per user or per request when used in the context
of a server, it is shared across all users and requests.

## Class: `MessageChannel`

<!-- YAML
added: v15.0.0
-->

The `MessageChannel` class. See [`MessageChannel`][] for more details.

## Class: `MessageEvent`

<!-- YAML
added: v15.0.0
-->

A browser-compatible implementation of {MessageEvent}.

## Class: `MessagePort`

<!-- YAML
added: v15.0.0
-->

The `MessagePort` class. See [`MessagePort`][] for more details.

## `module`

This variable may appear to be global but is not. See [`module`][].

## Class: `Navigator`

<!-- YAML
added: v21.0.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68555
    description: This API is no longer experimental.
-->

A partial implementation of the [Navigator API][].

Disable this API with the [`--no-global-navigator`][] CLI flag.

## `navigator`

<!-- YAML
added: v21.0.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68555
    description: This API is no longer experimental.
-->

* Type: {Navigator}

A partial implementation of [`window.navigator`][].

### `navigator.hardwareConcurrency`

<!-- YAML
added: v21.0.0
-->

* Type: {number}

The `navigator.hardwareConcurrency` read-only property returns the number of
logical processors available to the current Node.js instance.

```js
console.log(`This process is running on ${navigator.hardwareConcurrency} logical processors`);
```

### `navigator.language`

<!-- YAML
added: v21.2.0
-->

* Type: {string}

The `navigator.language` read-only property returns a string representing the
preferred language of the Node.js instance. The language will be determined by
the ICU library used by Node.js at runtime based on the
default language of the operating system.

The value is representing the language version as defined in [RFC 5646][].

The fallback value on builds without ICU is `'en-US'`.

```js
console.log(`The preferred language of the Node.js instance has the tag '${navigator.language}'`);
```

### `navigator.languages`

<!-- YAML
added: v21.2.0
-->

* Type: {string\[]}

The `navigator.languages` read-only property returns an array of strings
representing the preferred languages of the Node.js instance.
By default `navigator.languages` contains only the value of
`navigator.language`, which will be determined by the ICU library used by
Node.js at runtime based on the default language of the operating system.

The fallback value on builds without ICU is `['en-US']`.

```js
console.log(`The preferred languages are '${navigator.languages}'`);
```

### `navigator.locks`

<!-- YAML
added: v24.5.0
-->

> Stability: 1 - Experimental

* Type: {LockManager}

The `navigator.locks` read-only property returns a [`LockManager`][] instance that
can be used to coordinate access to resources that may be shared across multiple
threads within the same process. This global implementation matches the semantics
of the [browser `LockManager`][] API.

```mjs
// Request an exclusive lock
await navigator.locks.request('my_resource', async (lock) => {
  // The lock has been acquired.
  console.log(`Lock acquired: ${lock.name}`);
  // Lock is automatically released when the function returns
});

// Request a shared lock
await navigator.locks.request('shared_resource', { mode: 'shared' }, async (lock) => {
  // Multiple shared locks can be held simultaneously
  console.log(`Shared lock acquired: ${lock.name}`);
});
```

```cjs
// Request an exclusive lock
navigator.locks.request('my_resource', async (lock) => {
  // The lock has been acquired.
  console.log(`Lock acquired: ${lock.name}`);
  // Lock is automatically released when the function returns
}).then(() => {
  console.log('Lock released');
});

// Request a shared lock
navigator.locks.request('shared_resource', { mode: 'shared' }, async (lock) => {
  // Multiple shared locks can be held simultaneously
  console.log(`Shared lock acquired: ${lock.name}`);
}).then(() => {
  console.log('Shared lock released');
});
```

See [`worker_threads.locks`][] for detailed API documentation.

### `navigator.platform`

<!-- YAML
added: v21.2.0
-->

* Type: {string}

The `navigator.platform` read-only property returns a string identifying the
platform on which the Node.js instance is running.

```js
console.log(`This process is running on ${navigator.platform}`);
```

### `navigator.userAgent`

<!-- YAML
added: v21.1.0
-->

* Type: {string}

The `navigator.userAgent` read-only property returns user agent
consisting of the runtime name and major version number.

```js
console.log(`The user-agent is ${navigator.userAgent}`); // Prints "Node.js/21"
```

## `performance`

<!-- YAML
added: v16.0.0
-->

* Type: {Performance}

The [`perf_hooks.performance`][] object.

## Class: `PerformanceEntry`

<!-- YAML
added: v19.0.0
-->

The `PerformanceEntry` class. See [`PerformanceEntry`][] for more details.

## Class: `PerformanceMark`

<!-- YAML
added: v19.0.0
-->

The `PerformanceMark` class. See [`PerformanceMark`][] for more details.

## Class: `PerformanceMeasure`

<!-- YAML
added: v19.0.0
-->

The `PerformanceMeasure` class. See [`PerformanceMeasure`][] for more details.

## Class: `PerformanceObserver`

<!-- YAML
added: v19.0.0
-->

The `PerformanceObserver` class. See [`PerformanceObserver`][] for more details.

## Class: `PerformanceObserverEntryList`

<!-- YAML
added: v19.0.0
-->

The `PerformanceObserverEntryList` class. See
[`PerformanceObserverEntryList`][] for more details.

## Class: `PerformanceResourceTiming`

<!-- YAML
added: v19.0.0
-->

The `PerformanceResourceTiming` class. See [`PerformanceResourceTiming`][] for
more details.

## `process`

<!-- YAML
added: v0.1.7
-->

* Type: {Object}

The process object. See the [`process` object][] section.

## Class: `ProgressEvent`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.1 - Active development. Enable this API with the
> [`--experimental-fileapi`][] CLI flag.

An implementation of {ProgressEvent} from the [XMLHttpRequest Standard][].
`FileReader`
dispatches `ProgressEvent`s for `loadstart`, `progress`, `load`, `abort`,
`error`, and `loadend`. Those events do not bubble and are not cancelable.
`lengthComputable`, `loaded`, and `total` return the values they were
initialized to (`false`, `0`, and `0` when omitted). The File API's
"fire a progress event" algorithm does not set those three fields, so events
fired by `FileReader` leave them at the defaults.

```js
const event = new ProgressEvent('progress', {
  lengthComputable: true,
  loaded: 50,
  total: 100,
});
console.log(event.loaded / event.total); // Prints: 0.5
```

## `queueMicrotask(callback)`

<!-- YAML
added: v11.0.0
-->

* `callback` {() => void} Function to be queued.
* Returns: {undefined}

The `queueMicrotask()` method queues a microtask to invoke `callback`. If
`callback` throws an exception, the [`process` object][] `'uncaughtException'`
event will be emitted.

The microtask queue is managed by V8 and may be used in a similar manner to
the [`process.nextTick()`][] queue, which is managed by Node.js. The
`process.nextTick()` queue is always processed before the microtask queue
within each turn of the Node.js event loop.

```js
// Here, `queueMicrotask()` is used to ensure the 'load' event is always
// emitted asynchronously, and therefore consistently. Using
// `process.nextTick()` here would result in the 'load' event always emitting
// before any other promise jobs.

DataHandler.prototype.load = async function load(key) {
  const hit = this._cache.get(key);
  if (hit !== undefined) {
    queueMicrotask(() => {
      this.emit('load', hit);
    });
    return;
  }

  const data = await fetchData(key);
  this._cache.set(key, data);
  this.emit('load', data);
};
```

## Class: `QuotaExceededError`

<!-- YAML
added: v26.0.0
-->

* Extends: {DOMException}

The WHATWG {QuotaExceededError} class.

### `new QuotaExceededError([message[, options]])`

<!-- YAML
added: v26.0.0
-->

* `message` {string} A description of the error.
* `options` {Object}
  * `quota` {number} The available quota.
  * `requested` {number} The amount requested.

### `quotaExceededError.quota`

<!-- YAML
added: v26.0.0
-->

* Type: {number|null}

The available quota, or `null` if omitted.

### `quotaExceededError.requested`

<!-- YAML
added: v26.0.0
-->

* Type: {number|null}

The amount requested, or `null` if omitted.

## Class: `ReadableByteStreamController`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`ReadableByteStreamController`][].

## Class: `ReadableStream`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`ReadableStream`][].

## Class: `ReadableStreamBYOBReader`

<!-- YAML
added: v18.0.0
changes:
- version:
  - v23.11.0
  - v22.15.0
  pr-url: https://github.com/nodejs/node/pull/57510
  description: Marking the API stable.
-->

A browser-compatible implementation of [`ReadableStreamBYOBReader`][].

## Class: `ReadableStreamBYOBRequest`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`ReadableStreamBYOBRequest`][].

## Class: `ReadableStreamDefaultController`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`ReadableStreamDefaultController`][].

## Class: `ReadableStreamDefaultReader`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`ReadableStreamDefaultReader`][].

## Class: `Request`

<!-- YAML
added:
  - v17.5.0
  - v16.15.0
changes:
  - version:
    - v21.0.0
    pr-url: https://github.com/nodejs/node/pull/45684
    description: No longer experimental.
  - version: v18.0.0
    pr-url: https://github.com/nodejs/node/pull/41811
    description: No longer behind `--experimental-fetch` CLI flag.
-->

A browser-compatible implementation of {Request}.

## `require()`

This variable may appear to be global but is not. See [`require()`][].

## Class: `Response`

<!-- YAML
added:
  - v17.5.0
  - v16.15.0
changes:
  - version:
    - v21.0.0
    pr-url: https://github.com/nodejs/node/pull/45684
    description: No longer experimental.
  - version: v18.0.0
    pr-url: https://github.com/nodejs/node/pull/41811
    description: No longer behind `--experimental-fetch` CLI flag.
-->

A browser-compatible implementation of {Response}.

## `sessionStorage`

<!-- YAML
added: v22.4.0
changes:
  - version: v25.0.0
    pr-url: https://github.com/nodejs/node/pull/57666
    description: This API is no longer behind `--experimental-webstorage` runtime flag.
-->

> Stability: 1.2 - Release candidate. Disable this API with [`--no-experimental-webstorage`][].

* Type: {Storage}

A browser-compatible implementation of [`sessionStorage`][]. Data is stored in
memory, with a storage quota of 10 MB. `sessionStorage` data persists only within
the currently running process, and is not shared between workers.

## `setImmediate(callback[, ...args])`

<!-- YAML
added: v0.9.1
-->

[`setImmediate`][] is described in the [timers][] section.

## `setInterval(callback, delay[, ...args])`

<!-- YAML
added: v0.0.1
-->

[`setInterval`][] is described in the [timers][] section.

## `setTimeout(callback, delay[, ...args])`

<!-- YAML
added: v0.0.1
-->

[`setTimeout`][] is described in the [timers][] section.

## Class: `Storage`

<!-- YAML
added: v22.4.0
-->

> Stability: 1.2 - Release candidate. Disable this API with [`--no-experimental-webstorage`][].

A browser-compatible implementation of {Storage}.

### `storage.length`

<!-- YAML
added: v22.4.0
-->

* Type: {integer}

The number of stored keys.

### `storage.key(index)`

<!-- YAML
added: v22.4.0
-->

* `index` {integer} The zero-based index of the key.
* Returns: {string|null} The key at `index` or `null` if the index is out of range.

### `storage.getItem(key)`

<!-- YAML
added: v22.4.0
-->

* `key` {string}
* Returns: {string|null} The stored value or `null` if the key is absent.

### `storage.setItem(key, value)`

<!-- YAML
added: v22.4.0
-->

* `key` {string}
* `value` {string}
* Returns: {undefined}

Stores `value` under `key`, replacing any previous value.

### `storage.removeItem(key)`

<!-- YAML
added: v22.4.0
-->

* `key` {string}
* Returns: {undefined}

Removes the entry for `key` if present.

### `storage.clear()`

<!-- YAML
added: v22.4.0
-->

* Returns: {undefined}

Removes all entries.

## `structuredClone(value[, options])`

<!-- YAML
added: v17.0.0
-->

* `value` {any} The value to clone.
* `options` {Object}
  * `transfer` {Object\[]} Transferable objects to transfer to the clone.
* Returns: {any} A deep copy of `value`.

The WHATWG [`structuredClone`][] method.

## Class: `SubtleCrypto`

<!-- YAML
added:
  - v17.6.0
  - v16.15.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/42083
    description: No longer behind `--experimental-global-webcrypto` CLI flag.
-->

A browser-compatible implementation of {SubtleCrypto}. This global is available
only if the Node.js binary was compiled with including support for the
`node:crypto` module.

## Class: `TextDecoder`

<!-- YAML
added: v11.0.0
-->

An implementation of the [WHATWG Encoding Standard][] `TextDecoder` API.

```js
const decoder = new TextDecoder();
const u8arr = new Uint8Array([72, 101, 108, 108, 111]);
console.log(decoder.decode(u8arr)); // Hello
```

### WHATWG supported encodings

Per the [WHATWG Encoding Standard][], the encodings supported by the
`TextDecoder` API are outlined in the tables below. For each encoding,
one or more aliases may be used.

Different Node.js build configurations support different sets of encodings.
(see [Internationalization][])

#### Encodings supported by default (with full ICU data)

| Encoding           | Aliases                                                                                                                                                                                                                             |
| ------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `'ibm866'`         | `'866'`, `'cp866'`, `'csibm866'`                                                                                                                                                                                                    |
| `'iso-8859-2'`     | `'csisolatin2'`, `'iso-ir-101'`, `'iso8859-2'`, `'iso88592'`, `'iso_8859-2'`, `'iso_8859-2:1987'`, `'l2'`, `'latin2'`                                                                                                               |
| `'iso-8859-3'`     | `'csisolatin3'`, `'iso-ir-109'`, `'iso8859-3'`, `'iso88593'`, `'iso_8859-3'`, `'iso_8859-3:1988'`, `'l3'`, `'latin3'`                                                                                                               |
| `'iso-8859-4'`     | `'csisolatin4'`, `'iso-ir-110'`, `'iso8859-4'`, `'iso88594'`, `'iso_8859-4'`, `'iso_8859-4:1988'`, `'l4'`, `'latin4'`                                                                                                               |
| `'iso-8859-5'`     | `'csisolatincyrillic'`, `'cyrillic'`, `'iso-ir-144'`, `'iso8859-5'`, `'iso88595'`, `'iso_8859-5'`, `'iso_8859-5:1988'`                                                                                                              |
| `'iso-8859-6'`     | `'arabic'`, `'asmo-708'`, `'csiso88596e'`, `'csiso88596i'`, `'csisolatinarabic'`, `'ecma-114'`, `'iso-8859-6-e'`, `'iso-8859-6-i'`, `'iso-ir-127'`, `'iso8859-6'`, `'iso88596'`, `'iso_8859-6'`, `'iso_8859-6:1987'`                |
| `'iso-8859-7'`     | `'csisolatingreek'`, `'ecma-118'`, `'elot_928'`, `'greek'`, `'greek8'`, `'iso-ir-126'`, `'iso8859-7'`, `'iso88597'`, `'iso_8859-7'`, `'iso_8859-7:1987'`, `'sun_eu_greek'`                                                          |
| `'iso-8859-8'`     | `'csiso88598e'`, `'csisolatinhebrew'`, `'hebrew'`, `'iso-8859-8-e'`, `'iso-ir-138'`, `'iso8859-8'`, `'iso88598'`, `'iso_8859-8'`, `'iso_8859-8:1988'`, `'visual'`                                                                   |
| `'iso-8859-8-i'`   | `'csiso88598i'`, `'logical'`                                                                                                                                                                                                        |
| `'iso-8859-10'`    | `'csisolatin6'`, `'iso-ir-157'`, `'iso8859-10'`, `'iso885910'`, `'l6'`, `'latin6'`                                                                                                                                                  |
| `'iso-8859-13'`    | `'iso8859-13'`, `'iso885913'`                                                                                                                                                                                                       |
| `'iso-8859-14'`    | `'iso8859-14'`, `'iso885914'`                                                                                                                                                                                                       |
| `'iso-8859-15'`    | `'csisolatin9'`, `'iso8859-15'`, `'iso885915'`, `'iso_8859-15'`, `'l9'`                                                                                                                                                             |
| `'koi8-r'`         | `'cskoi8r'`, `'koi'`, `'koi8'`, `'koi8_r'`                                                                                                                                                                                          |
| `'koi8-u'`         | `'koi8-ru'`                                                                                                                                                                                                                         |
| `'macintosh'`      | `'csmacintosh'`, `'mac'`, `'x-mac-roman'`                                                                                                                                                                                           |
| `'windows-874'`    | `'dos-874'`, `'iso-8859-11'`, `'iso8859-11'`, `'iso885911'`, `'tis-620'`                                                                                                                                                            |
| `'windows-1250'`   | `'cp1250'`, `'x-cp1250'`                                                                                                                                                                                                            |
| `'windows-1251'`   | `'cp1251'`, `'x-cp1251'`                                                                                                                                                                                                            |
| `'windows-1252'`   | `'ansi_x3.4-1968'`, `'ascii'`, `'cp1252'`, `'cp819'`, `'csisolatin1'`, `'ibm819'`, `'iso-8859-1'`, `'iso-ir-100'`, `'iso8859-1'`, `'iso88591'`, `'iso_8859-1'`, `'iso_8859-1:1987'`, `'l1'`, `'latin1'`, `'us-ascii'`, `'x-cp1252'` |
| `'windows-1253'`   | `'cp1253'`, `'x-cp1253'`                                                                                                                                                                                                            |
| `'windows-1254'`   | `'cp1254'`, `'csisolatin5'`, `'iso-8859-9'`, `'iso-ir-148'`, `'iso8859-9'`, `'iso88599'`, `'iso_8859-9'`, `'iso_8859-9:1989'`, `'l5'`, `'latin5'`, `'x-cp1254'`                                                                     |
| `'windows-1255'`   | `'cp1255'`, `'x-cp1255'`                                                                                                                                                                                                            |
| `'windows-1256'`   | `'cp1256'`, `'x-cp1256'`                                                                                                                                                                                                            |
| `'windows-1257'`   | `'cp1257'`, `'x-cp1257'`                                                                                                                                                                                                            |
| `'windows-1258'`   | `'cp1258'`, `'x-cp1258'`                                                                                                                                                                                                            |
| `'x-mac-cyrillic'` | `'x-mac-ukrainian'`                                                                                                                                                                                                                 |
| `'gbk'`            | `'chinese'`, `'csgb2312'`, `'csiso58gb231280'`, `'gb2312'`, `'gb_2312'`, `'gb_2312-80'`, `'iso-ir-58'`, `'x-gbk'`                                                                                                                   |
| `'gb18030'`        |                                                                                                                                                                                                                                     |
| `'big5'`           | `'big5-hkscs'`, `'cn-big5'`, `'csbig5'`, `'x-x-big5'`                                                                                                                                                                               |
| `'euc-jp'`         | `'cseucpkdfmtjapanese'`, `'x-euc-jp'`                                                                                                                                                                                               |
| `'iso-2022-jp'`    | `'csiso2022jp'`                                                                                                                                                                                                                     |
| `'shift_jis'`      | `'csshiftjis'`, `'ms932'`, `'ms_kanji'`, `'shift-jis'`, `'sjis'`, `'windows-31j'`, `'x-sjis'`                                                                                                                                       |
| `'euc-kr'`         | `'cseuckr'`, `'csksc56011987'`, `'iso-ir-149'`, `'korean'`, `'ks_c_5601-1987'`, `'ks_c_5601-1989'`, `'ksc5601'`, `'ksc_5601'`, `'windows-949'`                                                                                      |

#### Encodings supported when Node.js is built with the `small-icu` option

| Encoding     | Aliases                         |
| ------------ | ------------------------------- |
| `'utf-8'`    | `'unicode-1-1-utf-8'`, `'utf8'` |
| `'utf-16le'` | `'utf-16'`                      |
| `'utf-16be'` |                                 |

#### Encodings supported when ICU is disabled

| Encoding     | Aliases                         |
| ------------ | ------------------------------- |
| `'utf-8'`    | `'unicode-1-1-utf-8'`, `'utf8'` |
| `'utf-16le'` | `'utf-16'`                      |

The `'iso-8859-16'` encoding listed in the [WHATWG Encoding Standard][]
is not supported.

### `new TextDecoder([encoding[, options]])`

* `encoding` {string} Identifies the `encoding` that this `TextDecoder` instance
  supports. **Default:** `'utf-8'`.
* `options` {Object}
  * `fatal` {boolean} `true` if decoding failures are fatal.
    This option is not supported when ICU is disabled
    (see [Internationalization][]). **Default:** `false`.
  * `ignoreBOM` {boolean} When `true`, the `TextDecoder` will include the byte
    order mark in the decoded result. When `false`, the byte order mark will
    be removed from the output. This option is only used when `encoding` is
    `'utf-8'`, `'utf-16be'`, or `'utf-16le'`. **Default:** `false`.

Creates a new `TextDecoder` instance. The `encoding` may specify one of the
supported encodings or an alias.

The `TextDecoder` class is also available on the global object.

### `textDecoder.decode([input[, options]])`

* `input` {ArrayBuffer|DataView|TypedArray} An `ArrayBuffer`, `DataView`, or
  `TypedArray` instance containing the encoded data.
* `options` {Object}
  * `stream` {boolean} `true` if additional chunks of data are expected.
    **Default:** `false`.
* Returns: {string}

Decodes the `input` and returns a string. If `options.stream` is `true`, any
incomplete byte sequences occurring at the end of the `input` are buffered
internally and emitted after the next call to `textDecoder.decode()`.

If `textDecoder.fatal` is `true`, decoding errors that occur will result in a
`TypeError` being thrown, and the decoder is reset so that the next call starts
fresh.

### `textDecoder.encoding`

* Type: {string}

The encoding supported by the `TextDecoder` instance.

### `textDecoder.fatal`

* Type: {boolean}

The value will be `true` if decoding errors result in a `TypeError` being
thrown.

### `textDecoder.ignoreBOM`

* Type: {boolean}

The value will be `true` if the decoding result will include the byte order
mark.

## Class: `TextDecoderStream`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`TextDecoderStream`][].

## Class: `TextEncoder`

<!-- YAML
added: v11.0.0
-->

An implementation of the [WHATWG Encoding Standard][] `TextEncoder` API. All
instances of `TextEncoder` only support UTF-8 encoding.

```js
const encoder = new TextEncoder();
const uint8array = encoder.encode('this is some data');
```

The `TextEncoder` class is also available on the global object.

### `textEncoder.encode([input])`

* `input` {string} The text to encode. **Default:** an empty string.
* Returns: {Uint8Array}

UTF-8 encodes the `input` string and returns a `Uint8Array` containing the
encoded bytes.

### `textEncoder.encodeInto(src, dest)`

<!-- YAML
added: v12.11.0
-->

* `src` {string} The text to encode.
* `dest` {Uint8Array} The array to hold the encode result.
* Returns: {Object}
  * `read` {number} The read Unicode code units of src.
  * `written` {number} The written UTF-8 bytes of dest.

UTF-8 encodes the `src` string to the `dest` Uint8Array and returns an object
containing the read Unicode code units and written UTF-8 bytes.

```js
const encoder = new TextEncoder();
const src = 'this is some data';
const dest = new Uint8Array(10);
const { read, written } = encoder.encodeInto(src, dest);
```

### `textEncoder.encoding`

* Type: {string}

The encoding supported by the `TextEncoder` instance. Always set to `'utf-8'`.

## Class: `TextEncoderStream`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`TextEncoderStream`][].

## Class: `TransformStream`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`TransformStream`][].

## Class: `TransformStreamDefaultController`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`TransformStreamDefaultController`][].

## Class: `URL`

<!-- YAML
added: v10.0.0
-->

The WHATWG `URL` class. See the [`URL`][] section.

## Class: `URLPattern`

<!-- YAML
added: v24.0.0
-->

The WHATWG `URLPattern` class. See the [`URLPattern`][] section.

## Class: `URLSearchParams`

<!-- YAML
added: v10.0.0
-->

The WHATWG `URLSearchParams` class. See the [`URLSearchParams`][] section.

## Class: `WebAssembly`

<!-- YAML
added: v8.0.0
-->

* Type: {Object}

The object that acts as the namespace for all W3C
[WebAssembly][webassembly-org] related functionality. See the
[Mozilla Developer Network][webassembly-mdn] for usage and compatibility.

## Class: `WebSocket`

<!-- YAML
added:
  - v21.0.0
  - v20.10.0
changes:
  - version: v27.0.0-alpha.0.0.0
    pr-url: https://github.com/nodejs/node/pull/65284
    description: No longer disableable with the `--no-experimental-websocket` CLI flag.
  - version: v22.4.0
    pr-url: https://github.com/nodejs/node/pull/53352
    description: No longer experimental.
  - version: v22.0.0
    pr-url: https://github.com/nodejs/node/pull/51594
    description: No longer behind `--experimental-websocket` CLI flag.
-->

A browser-compatible implementation of {WebSocket}.

## Class: `Worker`

<!-- YAML
added: v26.9.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/65323
    description: This feature is now enabled by default.
-->

> Stability: 1 - Experimental. Disable this API with the
> [`--no-experimental-web-worker`][] CLI flag.

* Extends: {EventTarget}

A mostly browser-compatible implementation of Web Workers of the [HTML Standard][],
implemented on top of [`node:worker_threads`][]. Threads created with it
are given the {DedicatedWorkerGlobalScope} API (`self`,
`name`, `location`, `navigator`, `postMessage()`, `close()`, and
`importScripts()`), in addition to the usual Node.js globals, such as `process`.

```js
// worker.js
addEventListener('message', (event) => {
  postMessage(`${event.data} from ${name}!`);
});
```

```js
// main.js
const worker = new Worker('./worker.js', { name: 'greeter' });

worker.addEventListener('message', (event) => {
  console.log(event.data); // Prints: Hello from greeter!
  worker.terminate();
});

worker.postMessage('Hello');
```

Because their lifetime and sharing model depend on origins and
browsing contexts, Node.js does not currently implement `SharedWorker`.

### `new Worker(scriptURL[, options])`

<!-- YAML
added: v26.9.0
-->

* `scriptURL` {string|URL} The worker's entry point.
* `options` {Object}
  * `name` {string} The worker's name.
  * `type` {string} Either `'classic'` or `'module'`. **Default:** `'classic'`.
  * `credentials` {string} The credentials mode for module workers.

### `worker.postMessage(message[, transferOrOptions])`

<!-- YAML
added: v26.9.0
-->

* `message` {any} The value to send to the worker.
* `transferOrOptions` {Object\[]|Object} A transfer list or an options object.
  * `transfer` {Object\[]} Objects to transfer with the message.
* Returns: {undefined}

### `worker.terminate()`

<!-- YAML
added: v26.9.0
-->

* Returns: {undefined}

Stops the worker and closes its message port.

### Loading worker scripts

Worker scripts are read synchronously from the local file system or from
memory rather than fetched over the network, which changes which URLs are
accepted and how failures are reported:

* `new Worker()` and `importScripts()` accept only `file:`, `data:`, and
  `blob:` URLs. Any other scheme makes `new Worker()` throw a
  `NotSupportedError` and `importScripts()` throw a `NetworkError`.
* A script that cannot be read makes `importScripts()` throw a `NetworkError`;
  for `new Worker()` it fires an `error` event at the `Worker` object.
* Redirects, the `nosniff` check, and HTTP MIME type validation do not apply.
  MIME types are validated only for `data:` and `blob:` URLs. The
  `credentials` option is validated for API compatibility but has no effect,
  since no network request is made.
* On the main thread, relative script URLs are resolved against the current
  working directory, because there is no document base URL. Within a worker
  they are resolved against the worker's own URL (as is done in the spec).
* For `blob:` URLs backed by a file, such as those returned by
  [`fs.openAsBlob()`][], the file is read synchronously when the script is
  loaded.

[Type stripping][type stripping] only applies to module workers loaded from
`file:` URLs. The `type` option, not the file extension, decides how an entry is
run, so a `.cts` entry is still evaluated as an ES module.

Package resolution within a Web Worker, including the entry point, its
dependencies, `import()`, `require()`, and `import.meta.resolve()`, applies
the `"worker"` [package condition][] in addition to the usual conditions.
Threads created through [`node:worker_threads`][] from within a Web Worker do
not apply it.

### Differences from the HTML Standard

Besides script loading, mentioned above:

* Node.js has no origin model, so same-origin and cross-origin distinctions do
  not exist and `location.origin` is `'null'` for every supported scheme.
* `close()` terminates the worker immediately instead of following the
  specification's "closing flag" algorithm, so code remaining in the current
  task after `close()` is not executed.
* The worker global is the normal Node.js global object with
  `DedicatedWorkerGlobalScope` inserted into its prototype chain, rather than
  a fresh global created from the interface. Node.js globals such as
  `process`, `Buffer`, and `require()` remain available to worker scripts.
* `ErrorEvent`s dispatched at `Worker` instances include `message` and
  `error`, but `filename`, `lineno`, and `colno` are always `''`, `0`, and
  `0`. An uncaught exception terminates the worker thread, and an unhandled
  `error` event is not propagated further: it neither reaches the parent's
  global scope nor affects the exit code of the process.
* The following {WorkerGlobalScope} events are never dispatched, although
  their handler properties exist: `languagechange`, `online`, and `offline`,
  since these concepts do not exist in Node.js; `rejectionhandled` and
  `unhandledrejection`, since Node.js exposes the equivalent does not
  implement the `PromiseRejectionEvent` interface or the per-rejection
  `preventDefault()` behavior required by the HTML Standard.
* Module workers loaded from `file:` URLs support [type stripping][].

### Web Workers and `node:worker_threads`

Every Web Worker is backed by a [`node:worker_threads`][] {Worker}, so the
two APIs share their threading, structured clone, and transfer semantics.
Inside a worker, \[`worker_threads.parentPort`]\[] is the port behind
`self.postMessage()` and the worker's `message` events, `isMainThread` is
`false`, and `workerData` is `undefined`.

Web Workers, like `node:worker_threads` workers, keep the event loop alive by
default. In Node.js, Web Workers implement the [Refable protocol][], and can be
ref'd and unref'd using `process.ref(worker)` and `process.unref(worker)`.

As a rule of thumb, use [`node:worker_threads`][] directly when a program
needs `workerData`, a custom `env` or `execArgv`, resource limits, stdio
redirection, the `'online'` and `'exit'` events, or `worker.threadId`;
`Worker` accepts only the `name`, `type`, and `credentials` options and,
per the specification, its `terminate()` returns `undefined`, rather than
a promise. Threads started through [`node:worker_threads`][] are ordinary
Node.js threads and do not get the worker global scope APIs.

## Class: `WritableStream`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`WritableStream`][].

## Class: `WritableStreamDefaultController`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`WritableStreamDefaultController`][].

## Class: `WritableStreamDefaultWriter`

<!-- YAML
added: v18.0.0
changes:
 - version:
    - v23.11.0
    - v22.15.0
   pr-url: https://github.com/nodejs/node/pull/57510
   description: Marking the API stable.
-->

A browser-compatible implementation of [`WritableStreamDefaultWriter`][].

[CommonJS module]: modules.md
[CommonJS modules]: modules.md
[ECMAScript module]: esm.md
[File API]: https://w3c.github.io/FileAPI/
[HTML Standard]: https://html.spec.whatwg.org/multipage/workers.html
[Internationalization]: intl.md
[Navigator API]: https://html.spec.whatwg.org/multipage/system-state.html#the-navigator-object
[RFC 5646]: https://www.rfc-editor.org/rfc/rfc5646.txt
[Refable protocol]: process.md#processrefmayberefable
[WHATWG Encoding Standard]: https://encoding.spec.whatwg.org/
[Web Crypto API]: webcrypto.md
[XMLHttpRequest Standard]: https://xhr.spec.whatwg.org/#interface-progressevent
[`--experimental-eventsource`]: cli.md#--experimental-eventsource
[`--experimental-fileapi`]: cli.md#--experimental-fileapi
[`--localstorage-file`]: cli.md#--localstorage-filefile
[`--no-experimental-web-worker`]: cli.md#--no-experimental-web-worker
[`--no-experimental-webstorage`]: cli.md#--no-experimental-webstorage
[`--no-global-navigator`]: cli.md#--no-global-navigator
[`ByteLengthQueuingStrategy`]: webstreams.md#class-bytelengthqueuingstrategy
[`CompressionStream`]: webstreams.md#class-compressionstream
[`CountQueuingStrategy`]: webstreams.md#class-countqueuingstrategy
[`DecompressionStream`]: webstreams.md#class-decompressionstream
[`EventTarget` and `Event` API]: events.md#eventtarget-and-event-api
[`FormData`]: #class-formdata
[`Headers`]: #class-headers
[`LockManager`]: worker_threads.md#class-lockmanager
[`MessageChannel`]: worker_threads.md#class-messagechannel
[`MessagePort`]: worker_threads.md#class-messageport
[`PerformanceEntry`]: perf_hooks.md#class-performanceentry
[`PerformanceMark`]: perf_hooks.md#class-performancemark
[`PerformanceMeasure`]: perf_hooks.md#class-performancemeasure
[`PerformanceObserverEntryList`]: perf_hooks.md#class-performanceobserverentrylist
[`PerformanceObserver`]: perf_hooks.md#class-performanceobserver
[`PerformanceResourceTiming`]: perf_hooks.md#class-performanceresourcetiming
[`ReadableByteStreamController`]: webstreams.md#class-readablebytestreamcontroller
[`ReadableStreamBYOBReader`]: webstreams.md#class-readablestreambyobreader
[`ReadableStreamBYOBRequest`]: webstreams.md#class-readablestreambyobrequest
[`ReadableStreamDefaultController`]: webstreams.md#class-readablestreamdefaultcontroller
[`ReadableStreamDefaultReader`]: webstreams.md#class-readablestreamdefaultreader
[`ReadableStream`]: webstreams.md#class-readablestream
[`Request`]: #class-request
[`Response`]: #class-response
[`TextDecoderStream`]: webstreams.md#class-textdecoderstream
[`TextEncoderStream`]: webstreams.md#class-textencoderstream
[`TransformStreamDefaultController`]: webstreams.md#class-transformstreamdefaultcontroller
[`TransformStream`]: webstreams.md#class-transformstream
[`URLPattern`]: url.md#class-urlpattern
[`URLSearchParams`]: url.md#class-urlsearchparams
[`URL`]: url.md#class-url
[`WritableStreamDefaultController`]: webstreams.md#class-writablestreamdefaultcontroller
[`WritableStreamDefaultWriter`]: webstreams.md#class-writablestreamdefaultwriter
[`WritableStream`]: webstreams.md#class-writablestream
[`__dirname`]: modules.md#__dirname
[`__filename`]: modules.md#__filename
[`abortSignal.reason`]: #abortsignalreason
[`buffer.atob()`]: buffer.md#bufferatobdata
[`buffer.btoa()`]: buffer.md#bufferbtoadata
[`clearImmediate`]: timers.md#clearimmediateimmediate
[`clearInterval`]: timers.md#clearintervaltimeout
[`clearTimeout`]: timers.md#cleartimeouttimeout
[`console`]: console.md
[`exports`]: modules.md#exports
[`fetch()`]: https://developer.mozilla.org/en-US/docs/Web/API/Window/fetch
[`fs.openAsBlob()`]: fs.md#fsopenasblobpath-options
[`fsPromises.readFile()`]: fs.md#fspromisesreadfilepath-options
[`globalThis`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/globalThis
[`localStorage`]: https://developer.mozilla.org/en-US/docs/Web/API/Window/localStorage
[`module`]: modules.md#module
[`node:fs`]: fs.md
[`node:vfs`]: vfs.md
[`node:worker_threads`]: worker_threads.md
[`perf_hooks.performance`]: perf_hooks.md#perf_hooksperformance
[`process.nextTick()`]: process.md#processnexttickcallback-args
[`process` object]: process.md#process
[`require()`]: modules.md#requireid
[`sessionStorage`]: https://developer.mozilla.org/en-US/docs/Web/API/Window/sessionStorage
[`setImmediate`]: timers.md#setimmediatecallback-args
[`setInterval`]: timers.md#setintervalcallback-delay-args
[`setTimeout`]: timers.md#settimeoutcallback-delay-args
[`structuredClone`]: https://developer.mozilla.org/en-US/docs/Web/API/Window/structuredClone
[`window.navigator`]: https://developer.mozilla.org/en-US/docs/Web/API/Window/navigator
[`worker_threads.locks`]: worker_threads.md#worker_threadslocks
[browser `LockManager`]: https://developer.mozilla.org/en-US/docs/Web/API/LockManager
[buffer section]: buffer.md
[built-in objects]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects
[package condition]: packages.md#conditional-exports
[timers]: timers.md
[type stripping]: typescript.md#type-stripping
[webassembly-mdn]: https://developer.mozilla.org/en-US/docs/WebAssembly
[webassembly-org]: https://webassembly.org
