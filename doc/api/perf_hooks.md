# Performance measurement APIs

<!--introduced_in=v8.5.0-->

> Stability: 2 - Stable

<!-- source_link=lib/perf_hooks.js -->

This module provides an implementation of a subset of the W3C
[Web Performance APIs][] as well as additional APIs for
Node.js-specific performance measurements.

Node.js supports the following [Web Performance APIs][]:

* [High Resolution Time][]
* [Performance Timeline][]
* [User Timing][]
* [Resource Timing][]

The [`node:perf_hooks/pprof`][] module collects profiles in the pprof format.

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

const obs = new PerformanceObserver((items) => {
  console.log(items.getEntries()[0].duration);
  performance.clearMarks();
});
obs.observe({ type: 'measure' });
performance.measure('Start to Now');

performance.mark('A');
doSomeLongRunningProcess(() => {
  performance.measure('A to Now', 'A');

  performance.mark('B');
  performance.measure('A to B', 'A', 'B');
});
```

```cjs
const { PerformanceObserver, performance } = require('node:perf_hooks');

const obs = new PerformanceObserver((items) => {
  console.log(items.getEntries()[0].duration);
});
obs.observe({ type: 'measure' });
performance.measure('Start to Now');

performance.mark('A');
(async function doSomeLongRunningProcess() {
  await new Promise((r) => setTimeout(r, 5000));
  performance.measure('A to Now', 'A');

  performance.mark('B');
  performance.measure('A to B', 'A', 'B');
})();
```

## `perf_hooks.performance`

<!-- YAML
added: v8.5.0
-->

An object that can be used to collect performance metrics from the current
Node.js instance. It is similar to [`window.performance`][] in browsers.

### `performance.clearMarks([name])`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* `name` {string}

If `name` is not provided, removes all `PerformanceMark` objects from the
Performance Timeline. If `name` is provided, removes only the named mark.

### `performance.clearMeasures([name])`

<!-- YAML
added: v16.7.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* `name` {string}

If `name` is not provided, removes all `PerformanceMeasure` objects from the
Performance Timeline. If `name` is provided, removes only the named measure.

### `performance.clearResourceTimings([name])`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* `name` {string}

If `name` is not provided, removes all `PerformanceResourceTiming` objects from
the Resource Timeline. If `name` is provided, removes only the named resource.

### `performance.eventLoopUtilization([utilization1[, utilization2]])`

<!-- YAML
added:
 - v14.10.0
 - v12.19.0
changes:
  - version:
      - v25.2.0
      - v24.12.0
    pr-url: https://github.com/nodejs/node/pull/60370
    description: Added `perf_hooks.eventLoopUtilization` alias.
-->

* `utilization1` {Object} The result of a previous call to
  `eventLoopUtilization()`.
* `utilization2` {Object} The result of a previous call to
  `eventLoopUtilization()` prior to `utilization1`.
* Returns: {Object}
  * `idle` {number}
  * `active` {number}
  * `utilization` {number}

This is an alias of [`perf_hooks.eventLoopUtilization()`][].

_This property is an extension by Node.js. It is not available in Web browsers._

### `performance.getEntries()`

<!-- YAML
added: v16.7.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* Returns: {PerformanceEntry\[]}

Returns a list of `PerformanceEntry` objects in chronological order with
respect to `performanceEntry.startTime`. If you are only interested in
performance entries of certain types or that have certain names, see
`performance.getEntriesByType()` and `performance.getEntriesByName()`.

### `performance.getEntriesByName(name[, type])`

<!-- YAML
added: v16.7.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* `name` {string}
* `type` {string}
* Returns: {PerformanceEntry\[]}

Returns a list of `PerformanceEntry` objects in chronological order
with respect to `performanceEntry.startTime` whose `performanceEntry.name` is
equal to `name`, and optionally, whose `performanceEntry.entryType` is equal to
`type`.

### `performance.getEntriesByType(type)`

<!-- YAML
added: v16.7.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* `type` {string}
* Returns: {PerformanceEntry\[]}

Returns a list of `PerformanceEntry` objects in chronological order
with respect to `performanceEntry.startTime` whose `performanceEntry.entryType`
is equal to `type`.

### `performance.mark(name[, options])`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver. The name argument is no longer optional.
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37136
    description: Updated to conform to the User Timing Level 3 specification.
-->

* `name` {string}
* `options` {Object}
  * `detail` {any} Additional optional detail to include with the mark.
  * `startTime` {number} An optional timestamp to be used as the mark time.
    **Default**: `performance.now()`.

Creates a new `PerformanceMark` entry in the Performance Timeline. A
`PerformanceMark` is a subclass of `PerformanceEntry` whose
`performanceEntry.entryType` is always `'mark'`, and whose
`performanceEntry.duration` is always `0`. Performance marks are used
to mark specific significant moments in the Performance Timeline.

The created `PerformanceMark` entry is put in the global Performance Timeline
and can be queried with `performance.getEntries`,
`performance.getEntriesByName`, and `performance.getEntriesByType`. When the
observation is performed, the entries should be cleared from the global
Performance Timeline manually with `performance.clearMarks`.

### `performance.markResourceTiming(timingInfo, requestedUrl, initiatorType, global, cacheMode, bodyInfo, responseStatus[, deliveryType])`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v22.2.0
    pr-url: https://github.com/nodejs/node/pull/51589
    description: Added bodyInfo, responseStatus, and deliveryType arguments.
-->

* `timingInfo` {Object} [Fetch Timing Info][]
* `requestedUrl` {string} The resource url
* `initiatorType` {string} The initiator name, e.g: 'fetch'
* `global` {Object}
* `cacheMode` {string} The cache mode must be an empty string ('') or 'local'
* `bodyInfo` {Object} [Fetch Response Body Info][]
* `responseStatus` {number} The response's status code
* `deliveryType` {string} The delivery type.  **Default:** `''`.

_This property is an extension by Node.js. It is not available in Web browsers._

Creates a new `PerformanceResourceTiming` entry in the Resource Timeline. A
`PerformanceResourceTiming` is a subclass of `PerformanceEntry` whose
`performanceEntry.entryType` is always `'resource'`. Performance resources
are used to mark moments in the Resource Timeline.

The created `PerformanceMark` entry is put in the global Resource Timeline
and can be queried with `performance.getEntries`,
`performance.getEntriesByName`, and `performance.getEntriesByType`. When the
observation is performed, the entries should be cleared from the global
Performance Timeline manually with `performance.clearResourceTimings`.

### `performance.measure(name[, startMarkOrOptions[, endMark]])`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37136
    description: Updated to conform to the User Timing Level 3 specification.
  - version:
      - v13.13.0
      - v12.16.3
    pr-url: https://github.com/nodejs/node/pull/32651
    description: Make `startMark` and `endMark` parameters optional.
-->

* `name` {string}
* `startMarkOrOptions` {string|Object} Optional.
  * `detail` {any} Additional optional detail to include with the measure.
  * `duration` {number} Duration between start and end times.
  * `end` {number|string} Timestamp to be used as the end time, or a string
    identifying a previously recorded mark.
  * `start` {number|string} Timestamp to be used as the start time, or a string
    identifying a previously recorded mark.
* `endMark` {string} Optional. Must be omitted if `startMarkOrOptions` is an
  {Object}.

Creates a new `PerformanceMeasure` entry in the Performance Timeline. A
`PerformanceMeasure` is a subclass of `PerformanceEntry` whose
`performanceEntry.entryType` is always `'measure'`, and whose
`performanceEntry.duration` measures the number of milliseconds elapsed since
`startMark` and `endMark`.

The `startMark` argument may identify any _existing_ `PerformanceMark` in the
Performance Timeline, or _may_ identify any of the timestamp properties
provided by the `PerformanceNodeTiming` class. If the named `startMark` does
not exist, an error is thrown.

The optional `endMark` argument must identify any _existing_ `PerformanceMark`
in the Performance Timeline or any of the timestamp properties provided by the
`PerformanceNodeTiming` class. `endMark` will be `performance.now()`
if no parameter is passed, otherwise if the named `endMark` does not exist, an
error will be thrown.

The created `PerformanceMeasure` entry is put in the global Performance Timeline
and can be queried with `performance.getEntries`,
`performance.getEntriesByName`, and `performance.getEntriesByType`. When the
observation is performed, the entries should be cleared from the global
Performance Timeline manually with `performance.clearMeasures`.

### `performance.nodeTiming`

<!-- YAML
added: v8.5.0
-->

* Type: {PerformanceNodeTiming}

_This property is an extension by Node.js. It is not available in Web browsers._

An instance of the `PerformanceNodeTiming` class that provides performance
metrics for specific Node.js operational milestones.

### `performance.now()`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

* Returns: {number}

Returns the current high resolution millisecond timestamp, where 0 represents
the start of the current `node` process.

### `performance.setResourceTimingBufferSize(maxSize)`

<!-- YAML
added: v18.8.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

Sets the global performance resource timing buffer size to the specified number
of "resource" type performance entry objects.

By default the max buffer size is set to 250.

### `performance.timeOrigin`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The [`timeOrigin`][] specifies the high resolution millisecond timestamp at
which the current `node` process began, measured in Unix time.

### `performance.timerify(fn[, options])`

<!-- YAML
added: v8.5.0
changes:
  - version:
      - v25.2.0
      - v24.12.0
    pr-url: https://github.com/nodejs/node/pull/60370
    description: Added `perf_hooks.timerify` alias.
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37475
    description: Added the histogram option.
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37136
    description: Re-implemented to use pure-JavaScript and the ability
                 to time async functions.
-->

* `fn` {Function}
* `options` {Object}
  * `histogram` {RecordableHistogram} A histogram object created using
    `perf_hooks.createHistogram()` that will record runtime durations in
    nanoseconds.

This is an alias of [`perf_hooks.timerify()`][].

_This property is an extension by Node.js. It is not available in Web browsers._

### `performance.toJSON()`

<!-- YAML
added: v16.1.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the `performance` object as
                 the receiver.
-->

An object which is JSON representation of the `performance` object. It
is similar to [`window.performance.toJSON`][] in browsers.

#### Event: `'resourcetimingbufferfull'`

<!-- YAML
added: v18.8.0
-->

The `'resourcetimingbufferfull'` event is fired when the global performance
resource timing buffer is full. Adjust resource timing buffer size with
`performance.setResourceTimingBufferSize()` or clear the buffer with
`performance.clearResourceTimings()` in the event listener to allow
more entries to be added to the performance timeline buffer.

## Class: `PerformanceEntry`

<!-- YAML
added: v8.5.0
-->

The constructor of this class is not exposed to users directly.

### `performanceEntry.duration`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceEntry` object as the receiver.
-->

* Type: {number}

The total number of milliseconds elapsed for this entry. This value will not
be meaningful for all Performance Entry types.

### `performanceEntry.entryType`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceEntry` object as the receiver.
-->

* Type: {string}

The type of the performance entry. It may be one of:

* `'dns'` (Node.js only)
* `'function'` (Node.js only)
* `'gc'` (Node.js only)
* `'http2'` (Node.js only)
* `'http'` (Node.js only)
* `'mark'` (available on the Web)
* `'measure'` (available on the Web)
* `'net'` (Node.js only)
* `'node'` (Node.js only)
* `'resource'` (available on the Web)

### `performanceEntry.name`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceEntry` object as the receiver.
-->

* Type: {string}

The name of the performance entry.

### `performanceEntry.startTime`

<!-- YAML
added: v8.5.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceEntry` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp marking the starting time of the
Performance Entry.

## Class: `PerformanceMark`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
-->

* Extends: {PerformanceEntry}

Exposes marks created via the `Performance.mark()` method.

### `performanceMark.detail`

<!-- YAML
added: v16.0.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceMark` object as the receiver.
-->

* Type: {any}

Additional detail specified when creating with `Performance.mark()` method.

## Class: `PerformanceMeasure`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
-->

* Extends: {PerformanceEntry}

Exposes measures created via the `Performance.measure()` method.

The constructor of this class is not exposed to users directly.

### `performanceMeasure.detail`

<!-- YAML
added: v16.0.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceMeasure` object as the receiver.
-->

* Type: {any}

Additional detail specified when creating with `Performance.measure()` method.

## Class: `PerformanceNodeEntry`

<!-- YAML
added: v19.0.0
-->

* Extends: {PerformanceEntry}

_This class is an extension by Node.js. It is not available in Web browsers._

Provides detailed Node.js timing data.

The constructor of this class is not exposed to users directly.

### `performanceNodeEntry.detail`

<!-- YAML
added: v16.0.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceNodeEntry` object as the receiver.
-->

* Type: {any}

Additional detail specific to the `entryType`.

### `performanceNodeEntry.flags`

<!-- YAML
added:
 - v13.9.0
 - v12.17.0
changes:
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37136
    description: Runtime deprecated. Now moved to the detail property
                 when entryType is 'gc'.
-->

> Stability: 0 - Deprecated: Use `performanceNodeEntry.detail` instead.

* Type: {number}

When `performanceEntry.entryType` is equal to `'gc'`, the `performance.flags`
property contains additional information about garbage collection operation.
The value may be one of:

* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_NO`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_CONSTRUCT_RETAINED`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_FORCED`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_SYNCHRONOUS_PHANTOM_PROCESSING`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_ALL_AVAILABLE_GARBAGE`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_ALL_EXTERNAL_MEMORY`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_SCHEDULE_IDLE`

### `performanceNodeEntry.kind`

<!-- YAML
added: v8.5.0
changes:
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37136
    description: Runtime deprecated. Now moved to the detail property
                 when entryType is 'gc'.
-->

> Stability: 0 - Deprecated: Use `performanceNodeEntry.detail` instead.

* Type: {number}

When `performanceEntry.entryType` is equal to `'gc'`, the `performance.kind`
property identifies the type of garbage collection operation that occurred.
The value may be one of:

* `perf_hooks.constants.NODE_PERFORMANCE_GC_MAJOR`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_MINOR`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_MINOR_MARK_SWEEP`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_INCREMENTAL`
* `perf_hooks.constants.NODE_PERFORMANCE_GC_WEAKCB`

### Garbage Collection ('gc') Details

When `performanceEntry.type` is equal to `'gc'`, the
`performanceNodeEntry.detail` property will be an {Object} with two properties:

* `kind` {number} One of:
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_MAJOR`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_MINOR`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_MINOR_MARK_SWEEP`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_INCREMENTAL`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_WEAKCB`
* `flags` {number} One of:
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_NO`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_CONSTRUCT_RETAINED`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_FORCED`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_SYNCHRONOUS_PHANTOM_PROCESSING`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_ALL_AVAILABLE_GARBAGE`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_ALL_EXTERNAL_MEMORY`
  * `perf_hooks.constants.NODE_PERFORMANCE_GC_FLAGS_SCHEDULE_IDLE`

### HTTP ('http') Details

When `performanceEntry.type` is equal to `'http'`, the
`performanceNodeEntry.detail` property will be an {Object} containing
additional information.

If `performanceEntry.name` is equal to `HttpClient`, the `detail`
will contain the following properties: `req`, `res`. And the `req` property
will be an {Object} containing `method`, `url`, `headers`, the `res` property
will be an {Object} containing `statusCode`, `statusMessage`, `headers`.

If `performanceEntry.name` is equal to `HttpRequest`, the `detail`
will contain the following properties: `req`, `res`. And the `req` property
will be an {Object} containing `method`, `url`, `headers`, the `res` property
will be an {Object} containing `statusCode`, `statusMessage`, `headers`.

This could add additional memory overhead and should only be used for
diagnostic purposes, not left turned on in production by default.

### HTTP/2 ('http2') Details

When `performanceEntry.type` is equal to `'http2'`, the
`performanceNodeEntry.detail` property will be an {Object} containing
additional performance information.

If `performanceEntry.name` is equal to `Http2Stream`, the `detail`
will contain the following properties:

* `bytesRead` {number} The number of `DATA` frame bytes received for this
  `Http2Stream`.
* `bytesWritten` {number} The number of `DATA` frame bytes sent for this
  `Http2Stream`.
* `id` {number} The identifier of the associated `Http2Stream`
* `timeToFirstByte` {number} The number of milliseconds elapsed between the
  `PerformanceEntry` `startTime` and the reception of the first `DATA` frame.
* `timeToFirstByteSent` {number} The number of milliseconds elapsed between
  the `PerformanceEntry` `startTime` and sending of the first `DATA` frame.
* `timeToFirstHeader` {number} The number of milliseconds elapsed between the
  `PerformanceEntry` `startTime` and the reception of the first header.

If `performanceEntry.name` is equal to `Http2Session`, the `detail` will
contain the following properties:

* `bytesRead` {number} The number of bytes received for this `Http2Session`.
* `bytesWritten` {number} The number of bytes sent for this `Http2Session`.
* `framesReceived` {number} The number of HTTP/2 frames received by the
  `Http2Session`.
* `framesSent` {number} The number of HTTP/2 frames sent by the `Http2Session`.
* `maxConcurrentStreams` {number} The maximum number of streams concurrently
  open during the lifetime of the `Http2Session`.
* `pingRTT` {number} The number of milliseconds elapsed since the transmission
  of a `PING` frame and the reception of its acknowledgment. Only present if
  a `PING` frame has been sent on the `Http2Session`.
* `streamAverageDuration` {number} The average duration (in milliseconds) for
  all `Http2Stream` instances.
* `streamCount` {number} The number of `Http2Stream` instances processed by
  the `Http2Session`.
* `type` {string} Either `'server'` or `'client'` to identify the type of
  `Http2Session`.

### Timerify ('function') Details

When `performanceEntry.type` is equal to `'function'`, the
`performanceNodeEntry.detail` property will be an {Array} listing
the input arguments to the timed function.

### Net ('net') Details

When `performanceEntry.type` is equal to `'net'`, the
`performanceNodeEntry.detail` property will be an {Object} containing
additional information.

If `performanceEntry.name` is equal to `connect`, the `detail`
will contain the following properties: `host`, `port`.

### DNS ('dns') Details

When `performanceEntry.type` is equal to `'dns'`, the
`performanceNodeEntry.detail` property will be an {Object} containing
additional information.

If `performanceEntry.name` is equal to `lookup`, the `detail`
will contain the following properties: `hostname`, `family`, `hints`, `verbatim`,
`addresses`.

If `performanceEntry.name` is equal to `lookupService`, the `detail` will
contain the following properties: `host`, `port`, `hostname`, `service`.

If `performanceEntry.name` is equal to `queryxxx` or `getHostByAddr`, the `detail` will
contain the following properties: `host`, `ttl`, `result`. The value of `result` is
same as the result of `queryxxx` or `getHostByAddr`.

## Class: `PerformanceNodeTiming`

<!-- YAML
added: v8.5.0
-->

* Extends: {PerformanceEntry}

_This property is an extension by Node.js. It is not available in Web browsers._

Provides timing details for Node.js itself. The constructor of this class
is not exposed to users.

### `performanceNodeTiming.bootstrapComplete`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The high resolution millisecond timestamp at which the Node.js process
completed bootstrapping. If bootstrapping has not yet finished, the property
has the value of -1.

### `performanceNodeTiming.environment`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The high resolution millisecond timestamp at which the Node.js environment was
initialized.

### `performanceNodeTiming.idleTime`

<!-- YAML
added:
  - v14.10.0
  - v12.19.0
-->

* Type: {number}

The high resolution millisecond timestamp of the amount of time the event loop
has been idle within the event loop's event provider (e.g. `epoll_wait`). This
does not take CPU usage into consideration. If the event loop has not yet
started (e.g., in the first tick of the main script), the property has the
value of 0.

### `performanceNodeTiming.loopExit`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The high resolution millisecond timestamp at which the Node.js event loop
exited. If the event loop has not yet exited, the property has the value of -1.
It can only have a value of not -1 in a handler of the [`'exit'`][] event.

### `performanceNodeTiming.loopStart`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The high resolution millisecond timestamp at which the Node.js event loop
started. If the event loop has not yet started (e.g., in the first tick of the
main script), the property has the value of -1.

### `performanceNodeTiming.nodeStart`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The high resolution millisecond timestamp at which the Node.js process was
initialized.

### `performanceNodeTiming.uvMetricsInfo`

<!-- YAML
added:
  - v22.8.0
  - v20.18.0
-->

* Type: {Object}
  * `loopCount` {number} Number of event loop iterations.
  * `events` {number} Number of events that have been processed by the event handler.
  * `eventsWaiting` {number} Number of events that were waiting to be processed when the event provider was called.

This is a wrapper to the `uv_metrics_info` function.
It returns the current set of event loop metrics.

The values are exact up to `Number.MAX_SAFE_INTEGER`. Use
[`performanceNodeTiming.uvMetricsInfoBigInt`][] to obtain the full 64-bit
values reported by libuv.

It is recommended to use this property inside a function whose execution was
scheduled using `setImmediate` to avoid collecting metrics before finishing all
operations scheduled during the current loop iteration.

```cjs
const { performance } = require('node:perf_hooks');

setImmediate(() => {
  console.log(performance.nodeTiming.uvMetricsInfo);
});
```

```mjs
import { performance } from 'node:perf_hooks';

setImmediate(() => {
  console.log(performance.nodeTiming.uvMetricsInfo);
});
```

### `performanceNodeTiming.uvMetricsInfoBigInt`

<!-- YAML
added:
 - v26.11.0
 - v24.23.0
-->

* Type: {Object}
  * `loopCount` {bigint} Number of event loop iterations.
  * `events` {bigint} Number of events that have been processed by the event handler.
  * `eventsWaiting` {bigint} Number of events that were waiting to be processed when the event provider was called.

The same as [`performanceNodeTiming.uvMetricsInfo`][], except that the values
are {bigint}s carrying the full 64-bit range reported by libuv.

Because `JSON.stringify()` cannot serialize {bigint} values, this property is
not enumerable and is not included in the output of
`performanceNodeTiming.toJSON()`. Copies of `performance.nodeTiming` made by
spreading its enumerable properties, for example, remain serializable.

```cjs
const { performance } = require('node:perf_hooks');

setImmediate(() => {
  console.log(performance.nodeTiming.uvMetricsInfoBigInt);
});
```

```mjs
import { performance } from 'node:perf_hooks';

setImmediate(() => {
  console.log(performance.nodeTiming.uvMetricsInfoBigInt);
});
```

### `performanceNodeTiming.v8Start`

<!-- YAML
added: v8.5.0
-->

* Type: {number}

The high resolution millisecond timestamp at which the V8 platform was
initialized.

## Class: `PerformanceResourceTiming`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
-->

* Extends: {PerformanceEntry}

Provides detailed network timing data regarding the loading of an application's
resources.

The constructor of this class is not exposed to users directly.

### `performanceResourceTiming.workerStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp at immediately before dispatching
the `fetch` request. If the resource is not intercepted by a worker the property
will always return 0.

### `performanceResourceTiming.redirectStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp that represents the start time
of the fetch which initiates the redirect.

### `performanceResourceTiming.redirectEnd`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp that will be created immediately after
receiving the last byte of the response of the last redirect.

### `performanceResourceTiming.fetchStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp immediately before the Node.js starts
to fetch the resource.

### `performanceResourceTiming.domainLookupStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp immediately before the Node.js starts
the domain name lookup for the resource.

### `performanceResourceTiming.domainLookupEnd`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
after the Node.js finished the domain name lookup for the resource.

### `performanceResourceTiming.connectStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
before Node.js starts to establish the connection to the server to retrieve
the resource.

### `performanceResourceTiming.connectEnd`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
after Node.js finishes establishing the connection to the server to retrieve
the resource.

### `performanceResourceTiming.secureConnectionStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
before Node.js starts the handshake process to secure the current connection.

### `performanceResourceTiming.requestStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
before Node.js receives the first byte of the response from the server.

### `performanceResourceTiming.finalResponseHeadersStart`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
after Node.js receives the first byte of the final response,
as opposed to an interim response.

### `performanceResourceTiming.firstInterimResponseStart`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
after Node.js receives the first byte of the first interim response, such as
a `103 Early Hints` response.

### `performanceResourceTiming.responseStart`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version:
    - v26.9.0
    - v24.22.0
    pr-url: https://github.com/nodejs/node/pull/65017
    description: This property now returns `firstInterimResponseStart`
                 when it is non-zero.
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
after Node.js receives the first byte of the response from the server. This
is `firstInterimResponseStart` when it is non-zero, and
`finalResponseHeadersStart` otherwise.

### `performanceResourceTiming.responseEnd`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

The high resolution millisecond timestamp representing the time immediately
after Node.js receives the last byte of the resource or immediately before
the transport connection is closed, whichever comes first.

### `performanceResourceTiming.transferSize`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

A number representing the size (in octets) of the fetched resource. The size
includes the response header fields plus the response payload body.

### `performanceResourceTiming.encodedBodySize`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

A number representing the size (in octets) received from the fetch
(HTTP or cache), of the payload body, before removing any applied
content-codings.

### `performanceResourceTiming.decodedBodySize`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This property getter must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

* Type: {number}

A number representing the size (in octets) received from the fetch
(HTTP or cache), of the message body, after removing any applied
content-codings.

### `performanceResourceTiming.renderBlockingStatus`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

* Type: {string}

The render blocking status of the resource. It is either `'blocking'` or `'non-blocking'`.

### `performanceResourceTiming.contentType`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

* Type: {string}

The minimized MIME type of the content of the fetched resource, or an empty
string if it cannot be determined.

### `performanceResourceTiming.contentEncoding`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

* Type: {string}

The content encoding of the fetched resource, such as `'gzip'` or `'br'`.

### `performanceResourceTiming.toJSON()`

<!-- YAML
added:
  - v18.2.0
  - v16.17.0
changes:
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44483
    description: This method must be called with the
                 `PerformanceResourceTiming` object as the receiver.
-->

Returns a `object` that is the JSON representation of the
`PerformanceResourceTiming` object

## Class: `PerformanceObserver`

<!-- YAML
added: v8.5.0
-->

### `PerformanceObserver.supportedEntryTypes`

<!-- YAML
added: v16.0.0
-->

* Type: {string\[]}

Get supported types.

### `new PerformanceObserver(callback)`

<!-- YAML
added: v8.5.0
changes:
  - version: v18.0.0
    pr-url: https://github.com/nodejs/node/pull/41678
    description: Passing an invalid callback to the `callback` argument
                 now throws `ERR_INVALID_ARG_TYPE` instead of
                 `ERR_INVALID_CALLBACK`.
-->

* `callback` {Function}
  * `list` {PerformanceObserverEntryList}
  * `observer` {PerformanceObserver}

`PerformanceObserver` objects provide notifications when new
`PerformanceEntry` instances have been added to the Performance Timeline.

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

const obs = new PerformanceObserver((list, observer) => {
  console.log(list.getEntries());

  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ entryTypes: ['mark'], buffered: true });

performance.mark('test');
```

```cjs
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

const obs = new PerformanceObserver((list, observer) => {
  console.log(list.getEntries());

  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ entryTypes: ['mark'], buffered: true });

performance.mark('test');
```

Because `PerformanceObserver` instances introduce their own additional
performance overhead, instances should not be left subscribed to notifications
indefinitely. Users should disconnect observers as soon as they are no
longer needed.

The `callback` is invoked when a `PerformanceObserver` is
notified about new `PerformanceEntry` instances. The callback receives a
`PerformanceObserverEntryList` instance and a reference to the
`PerformanceObserver`.

### `performanceObserver.disconnect()`

<!-- YAML
added: v8.5.0
-->

Disconnects the `PerformanceObserver` instance from all notifications.

### `performanceObserver.observe(options)`

<!-- YAML
added: v8.5.0
changes:
  - version: v16.7.0
    pr-url: https://github.com/nodejs/node/pull/39297
    description: Updated to conform to Performance Timeline Level 2. The
                 buffered option has been added back.
  - version: v16.0.0
    pr-url: https://github.com/nodejs/node/pull/37136
    description: Updated to conform to User Timing Level 3. The
                 buffered option has been removed.
-->

* `options` {Object}
  * `type` {string} A single {PerformanceEntry} type. Must not be given
    if `entryTypes` is already specified.
  * `entryTypes` {string\[]} An array of strings identifying the types of
    {PerformanceEntry} instances the observer is interested in. If not
    provided an error will be thrown.
  * `buffered` {boolean} If true, the observer callback is called with a
    list global `PerformanceEntry` buffered entries. If false, only
    `PerformanceEntry`s created after the time point are sent to the
    observer callback. **Default:** `false`.

Subscribes the {PerformanceObserver} instance to notifications of new
{PerformanceEntry} instances identified either by `options.entryTypes`
or `options.type`:

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

const obs = new PerformanceObserver((list, observer) => {
  // Called once asynchronously. `list` contains three items.
});
obs.observe({ type: 'mark' });

for (let n = 0; n < 3; n++)
  performance.mark(`test${n}`);
```

```cjs
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

const obs = new PerformanceObserver((list, observer) => {
  // Called once asynchronously. `list` contains three items.
});
obs.observe({ type: 'mark' });

for (let n = 0; n < 3; n++)
  performance.mark(`test${n}`);
```

### `performanceObserver.takeRecords()`

<!-- YAML
added: v16.0.0
-->

* Returns: {PerformanceEntry\[]} Current list of entries stored in the performance observer, emptying it out.

## Class: `PerformanceObserverEntryList`

<!-- YAML
added: v8.5.0
-->

The `PerformanceObserverEntryList` class is used to provide access to the
`PerformanceEntry` instances passed to a `PerformanceObserver`.
The constructor of this class is not exposed to users.

### `performanceObserverEntryList.getEntries()`

<!-- YAML
added: v8.5.0
-->

* Returns: {PerformanceEntry\[]}

Returns a list of `PerformanceEntry` objects in chronological order
with respect to `performanceEntry.startTime`.

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

const obs = new PerformanceObserver((perfObserverList, observer) => {
  console.log(perfObserverList.getEntries());
  /**
   * [
   *   PerformanceEntry {
   *     name: 'test',
   *     entryType: 'mark',
   *     startTime: 81.465639,
   *     duration: 0,
   *     detail: null
   *   },
   *   PerformanceEntry {
   *     name: 'meow',
   *     entryType: 'mark',
   *     startTime: 81.860064,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */

  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ type: 'mark' });

performance.mark('test');
performance.mark('meow');
```

```cjs
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

const obs = new PerformanceObserver((perfObserverList, observer) => {
  console.log(perfObserverList.getEntries());
  /**
   * [
   *   PerformanceEntry {
   *     name: 'test',
   *     entryType: 'mark',
   *     startTime: 81.465639,
   *     duration: 0,
   *     detail: null
   *   },
   *   PerformanceEntry {
   *     name: 'meow',
   *     entryType: 'mark',
   *     startTime: 81.860064,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */

  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ type: 'mark' });

performance.mark('test');
performance.mark('meow');
```

### `performanceObserverEntryList.getEntriesByName(name[, type])`

<!-- YAML
added: v8.5.0
-->

* `name` {string}
* `type` {string}
* Returns: {PerformanceEntry\[]}

Returns a list of `PerformanceEntry` objects in chronological order
with respect to `performanceEntry.startTime` whose `performanceEntry.name` is
equal to `name`, and optionally, whose `performanceEntry.entryType` is equal to
`type`.

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

const obs = new PerformanceObserver((perfObserverList, observer) => {
  console.log(perfObserverList.getEntriesByName('meow'));
  /**
   * [
   *   PerformanceEntry {
   *     name: 'meow',
   *     entryType: 'mark',
   *     startTime: 98.545991,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */
  console.log(perfObserverList.getEntriesByName('nope')); // []

  console.log(perfObserverList.getEntriesByName('test', 'mark'));
  /**
   * [
   *   PerformanceEntry {
   *     name: 'test',
   *     entryType: 'mark',
   *     startTime: 63.518931,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */
  console.log(perfObserverList.getEntriesByName('test', 'measure')); // []

  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ entryTypes: ['mark', 'measure'] });

performance.mark('test');
performance.mark('meow');
```

```cjs
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

const obs = new PerformanceObserver((perfObserverList, observer) => {
  console.log(perfObserverList.getEntriesByName('meow'));
  /**
   * [
   *   PerformanceEntry {
   *     name: 'meow',
   *     entryType: 'mark',
   *     startTime: 98.545991,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */
  console.log(perfObserverList.getEntriesByName('nope')); // []

  console.log(perfObserverList.getEntriesByName('test', 'mark'));
  /**
   * [
   *   PerformanceEntry {
   *     name: 'test',
   *     entryType: 'mark',
   *     startTime: 63.518931,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */
  console.log(perfObserverList.getEntriesByName('test', 'measure')); // []

  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ entryTypes: ['mark', 'measure'] });

performance.mark('test');
performance.mark('meow');
```

### `performanceObserverEntryList.getEntriesByType(type)`

<!-- YAML
added: v8.5.0
-->

* `type` {string}
* Returns: {PerformanceEntry\[]}

Returns a list of `PerformanceEntry` objects in chronological order
with respect to `performanceEntry.startTime` whose `performanceEntry.entryType`
is equal to `type`.

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

const obs = new PerformanceObserver((perfObserverList, observer) => {
  console.log(perfObserverList.getEntriesByType('mark'));
  /**
   * [
   *   PerformanceEntry {
   *     name: 'test',
   *     entryType: 'mark',
   *     startTime: 55.897834,
   *     duration: 0,
   *     detail: null
   *   },
   *   PerformanceEntry {
   *     name: 'meow',
   *     entryType: 'mark',
   *     startTime: 56.350146,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */
  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ type: 'mark' });

performance.mark('test');
performance.mark('meow');
```

```cjs
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

const obs = new PerformanceObserver((perfObserverList, observer) => {
  console.log(perfObserverList.getEntriesByType('mark'));
  /**
   * [
   *   PerformanceEntry {
   *     name: 'test',
   *     entryType: 'mark',
   *     startTime: 55.897834,
   *     duration: 0,
   *     detail: null
   *   },
   *   PerformanceEntry {
   *     name: 'meow',
   *     entryType: 'mark',
   *     startTime: 56.350146,
   *     duration: 0,
   *     detail: null
   *   }
   * ]
   */
  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ type: 'mark' });

performance.mark('test');
performance.mark('meow');
```

## `perf_hooks.createHistogram([options])`

<!-- YAML
added:
  - v15.9.0
  - v14.18.0
-->

* `options` {Object}
  * `lowest` {number|bigint} The lowest discernible value. Must be an integer
    value greater than 0. **Default:** `1`.
  * `highest` {number|bigint} The highest recordable value. Must be an integer
    value that is equal to or greater than two times `lowest`.
    **Default:** `Number.MAX_SAFE_INTEGER`.
  * `figures` {number} The number of accuracy digits. Must be a number between
    `1` and `5`. **Default:** `3`.
  * `halfLife` {number} The EWMA half-life in number of samples. When set to
    a value greater than 0, the histogram tracks an exponentially weighted
    moving average and standard deviation, accessible via
    `histogram.ewmaMean` and `histogram.ewmaStddev`. After `halfLife`
    recordings, a value's influence has decayed to 50%. **Default:** `0`
    (disabled).
  * `threshold` {number} An SLO threshold value. When set together with
    `halfLife`, the histogram tracks a smoothed error rate for values
    exceeding this threshold, accessible via `histogram.ewmaErrorRate` and
    `histogram.burnRate()`. **Default:** `0` (disabled).
* Returns: {RecordableHistogram}

Returns a {RecordableHistogram}.

## `perf_hooks.createSlidingWindowHistogram(options)`

<!-- YAML
added:
  - v26.10.0
  - v24.22.0
-->

* `options` {Object}
  * `chunks` {number} The number of histogram chunks retained. Must be an
    integer between `1` and `1024`.
  * `chunkDuration` {number} The duration of each chunk in milliseconds. Must
    be an integer between `1` and `18_446_744_073_709`. Exactly one of
    `chunkDuration` and `recordsPerChunk` must be specified.
  * `recordsPerChunk` {number} The number of calls to `record()` assigned to
    each chunk. Must be an integer between `1` and `Number.MAX_SAFE_INTEGER`.
    Exactly one of `chunkDuration` and `recordsPerChunk` must be specified.
  * `lowest` {number|bigint} The lowest discernible value. Must be an integer
    value greater than `0`. **Default:** `1`.
  * `highest` {number|bigint} The highest recordable value. Must be an integer
    value that is equal to or greater than two times `lowest`.
    **Default:** `Number.MAX_SAFE_INTEGER`.
  * `figures` {number} The number of accuracy digits. Must be an integer between
    `1` and `5`. **Default:** `3`.
* Returns: {SlidingWindowHistogram}

Creates a {SlidingWindowHistogram} that retains the latest `chunks` histogram
chunks. Rotation is lazy and does not create a timer. Time-based rotation is
evaluated when `record()` or `snapshot()` is called. Count-based rotation is
evaluated when `record()` is called.

One histogram chunk is allocated during construction. Additional chunks are
allocated lazily. The maximum native memory used by the window scales with
`chunks` and with the `lowest`, `highest`, and `figures` histogram options.

The window boundary has chunk-level precision. With `N` chunks of duration
`D`, a recorded value is retained for between `(N - 1) * D` and `N * D`
milliseconds. Once a count-based window is populated, it retains between
`(N - 1) * C + 1` and `N * C` recording attempts, where `C` is
`recordsPerChunk`. Recording attempts which exceed `highest` are included when
determining count-based rotation.

```js
const { createSlidingWindowHistogram } = require('node:perf_hooks');

const window = createSlidingWindowHistogram({
  chunks: 6,
  chunkDuration: 10_000,
});

window.record(20_000_000);

// Materialize the current window as an independent Histogram.
const snapshot = window.snapshot();
console.log(snapshot.percentile(99));
```

## `perf_hooks.importHistogram(data)`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
changes:
  - version: v26.11.0
    pr-url: https://github.com/nodejs/node/pull/66098
    description: Format version 2 is supported. Unknown keys in version 2
                 data are ignored.
-->

* `data` {Uint8Array} A CBOR-encoded histogram previously produced by
  [`histogram.export()`][].
* Returns: {RecordableHistogram}

Reconstructs a histogram from a CBOR-encoded `Uint8Array`. The returned
histogram is a full {RecordableHistogram} with all bucket data, configuration,
and EWMA state restored. New values can be recorded into it.

Data in any format version produced by [`histogram.export()`][] can be
imported. See [histogram export format compatibility][] for details.

```js
const { createHistogram, importHistogram } = require('node:perf_hooks');

const h = createHistogram();
for (let i = 1; i <= 1000; i++) h.record(i);

// Serialize and reconstruct
const data = h.export();
const h2 = importHistogram(data);

console.log(h2.count);          // 1000
console.log(h2.percentile(99)); // Same as h.percentile(99)
```

## `perf_hooks.eventLoopUtilization([utilization1[, utilization2]])`

<!-- YAML
added:
  - v25.2.0
  - v24.12.0
-->

* `utilization1` {Object} The result of a previous call to
  `eventLoopUtilization()`.
* `utilization2` {Object} The result of a previous call to
  `eventLoopUtilization()` prior to `utilization1`.
* Returns: {Object}
  * `idle` {number}
  * `active` {number}
  * `utilization` {number}

The `eventLoopUtilization()` function returns an object that contains the
cumulative duration of time the event loop has been both idle and active as a
high resolution milliseconds timer. The `utilization` value is the calculated
Event Loop Utilization (ELU).

If bootstrapping has not yet finished on the main thread the properties have
the value of `0`. The ELU is immediately available on [Worker threads][] since
bootstrap happens within the event loop.

Both `utilization1` and `utilization2` are optional parameters.

If `utilization1` is passed, then the delta between the current call's `active`
and `idle` times, as well as the corresponding `utilization` value are
calculated and returned (similar to [`process.hrtime()`][]).

If `utilization1` and `utilization2` are both passed, then the delta is
calculated between the two arguments. This is a convenience option because,
unlike [`process.hrtime()`][], calculating the ELU is more complex than a
single subtraction.

ELU is similar to CPU utilization, except that it only measures event loop
statistics and not CPU usage. It represents the percentage of time the event
loop has spent outside the event loop's event provider (e.g. `epoll_wait`).
No other CPU idle time is taken into consideration. The following is an example
of how a mostly idle process will have a high ELU.

```mjs
import { eventLoopUtilization } from 'node:perf_hooks';
import { spawnSync } from 'node:child_process';

setImmediate(() => {
  const elu = eventLoopUtilization();
  spawnSync('sleep', ['5']);
  console.log(eventLoopUtilization(elu).utilization);
});
```

```cjs
const { eventLoopUtilization } = require('node:perf_hooks');
const { spawnSync } = require('node:child_process');

setImmediate(() => {
  const elu = eventLoopUtilization();
  spawnSync('sleep', ['5']);
  console.log(eventLoopUtilization(elu).utilization);
});
```

Although the CPU is mostly idle while running this script, the value of
`utilization` is `1`. This is because the call to
[`child_process.spawnSync()`][] blocks the event loop from proceeding.

Passing in a user-defined object instead of the result of a previous call to
`eventLoopUtilization()` will lead to undefined behavior. The return values
are not guaranteed to reflect any correct state of the event loop.

## `perf_hooks.monitorEventLoopDelay([options])`

<!-- YAML
added: v11.10.0
changes:
  - version: v26.11.0
    pr-url: https://github.com/nodejs/node/pull/66115
    description: Added the `lowest`, `highest`, and `figures` options.
  - version:
     - v26.5.0
     - v24.19.0
    pr-url: https://github.com/nodejs/node/pull/62935
    description: Added the `samplePerIteration` option.
-->

* `options` {Object}
  * `samplePerIteration` {boolean} When `true`, samples are taken once per
    event loop iteration. **Default:** `false`.
  * `resolution` {number} The sampling rate in milliseconds for interval-based
    sampling. Must be greater than zero. This option is ignored when
    `samplePerIteration` is `true`. **Default:** `10`.
  * `lowest` {number|bigint} The lowest discernible delay, in nanoseconds. Must
    be an integer value greater than `0`. **Default:** `1` when
    `samplePerIteration` is `true`, otherwise `1000`.
  * `highest` {number|bigint} The highest recordable delay, in nanoseconds.
    Must be an integer value that is equal to or greater than two times
    `lowest`. **Default:** `2n ** 63n - 1n`.
  * `figures` {number} The number of accuracy digits. Must be an integer
    between `1` and `5`. **Default:** `3`.
* Returns: {ELDHistogram}

_This property is an extension by Node.js. It is not available in Web browsers._

Creates a histogram object that samples and reports the event loop delay over
time. The delays will be reported in nanoseconds.

By default, the histogram is updated by a timer using the configured
`resolution`. When `samplePerIteration` is `true`, samples are taken once per
event loop iteration using `uv_prepare_t` and `uv_check_t` hooks. In that mode,
the histogram does not keep the loop alive or force additional iterations when
the application is idle.
The two sampling modes produce significantly different results and should not
be compared directly.

The `lowest`, `highest`, and `figures` options configure the histogram as they
do for [`perf_hooks.createHistogram()`][]. `lowest` must be greater than `0`
because an event loop delay of zero is not possible: the event loop has a
minimal overhead, and the measurement itself depends on the event loop turning.
Delays greater than `highest` are not recorded, and are counted by
[`histogram.exceeds`][] instead. With interval-based sampling, every sample
includes the `resolution`, so `highest` should be well above
`resolution * 1e6`. The histogram's memory use depends on these options, not
on the number of samples.

```mjs
import { monitorEventLoopDelay } from 'node:perf_hooks';

const h = monitorEventLoopDelay({ resolution: 20 });
h.enable();
// Do something.
h.disable();
console.log(h.min);
console.log(h.max);
console.log(h.mean);
console.log(h.stddev);
console.log(h.percentiles);
console.log(h.percentile(50));
console.log(h.percentile(99));
```

```cjs
const { monitorEventLoopDelay } = require('node:perf_hooks');
const h = monitorEventLoopDelay({ resolution: 20 });
h.enable();
// Do something.
h.disable();
console.log(h.min);
console.log(h.max);
console.log(h.mean);
console.log(h.stddev);
console.log(h.percentiles);
console.log(h.percentile(50));
console.log(h.percentile(99));
```

## `perf_hooks.timerify(fn[, options])`

<!-- YAML
added:
  - v25.2.0
  - v24.12.0
-->

* `fn` {Function}
* `options` {Object}
  * `histogram` {RecordableHistogram} A histogram object created using
    `perf_hooks.createHistogram()` that will record runtime durations in
    nanoseconds.

_This property is an extension by Node.js. It is not available in Web browsers._

Wraps a function within a new function that measures the running time of the
wrapped function. A `PerformanceObserver` must be subscribed to the `'function'`
event type in order for the timing details to be accessed.

```mjs
import { timerify, performance, PerformanceObserver } from 'node:perf_hooks';

function someFunction() {
  console.log('hello world');
}

const wrapped = timerify(someFunction);

const obs = new PerformanceObserver((list) => {
  console.log(list.getEntries()[0].duration);

  performance.clearMarks();
  performance.clearMeasures();
  obs.disconnect();
});
obs.observe({ entryTypes: ['function'] });

// A performance timeline entry will be created
wrapped();
```

```cjs
const {
  timerify,
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

function someFunction() {
  console.log('hello world');
}

const wrapped = timerify(someFunction);

const obs = new PerformanceObserver((list) => {
  console.log(list.getEntries()[0].duration);

  performance.clearMarks();
  performance.clearMeasures();
  obs.disconnect();
});
obs.observe({ entryTypes: ['function'] });

// A performance timeline entry will be created
wrapped();
```

If the wrapped function returns a promise, a finally handler will be attached
to the promise and the duration will be reported once the finally handler is
invoked.

## Class: `Histogram`

<!-- YAML
added: v11.10.0
-->

### `histogram.burnRate(sloTarget)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `sloTarget` {number} The SLO target as a fraction between 0 and 1
  (exclusive). For example, `0.999` for a 99.9% SLO.
* Returns: {number}

Returns the SLO burn rate: `ewmaErrorRate / (1 - sloTarget)`. A burn rate
of 1 means the error budget will be exactly exhausted over the SLO window.
A burn rate greater than 1 means it is being consumed faster than allowed.
Requires the histogram to have been created with both `halfLife` and
`threshold` options.

```js
const { createHistogram } = require('node:perf_hooks');

// Track latency with a 200ms SLO threshold, half-life of 100 samples
const h = createHistogram({ halfLife: 100, threshold: 200_000_000 });

// ... record latency values ...

// Check burn rate against a 99.9% SLO
const rate = h.burnRate(0.999);
if (rate > 1) {
  console.log(`SLO burn rate: ${rate.toFixed(2)}x — error budget depleting`);
}
```

### `histogram.count`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* Type: {number}

The number of samples recorded by the histogram.

### `histogram.countBigInt`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* Type: {bigint}

The number of samples recorded by the histogram.

### `histogram.ccdf(value)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `value` {number} The value to query.
* Returns: {number} A probability between 0.0 and 1.0.

Returns the complementary cumulative distribution function (CCDF) value
for the given value, representing the probability that a recorded value
will exceed `value`. Equivalent to `1 - histogram.cdf(value)`.

### `histogram.cdf(value)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `value` {number} The value to query.
* Returns: {number} A probability between 0.0 and 1.0.

Returns the cumulative distribution function (CDF) value for the given
value, representing the probability that a recorded value will be less
than or equal to `value`. This is the inverse operation of
`histogram.percentile()`.

### `histogram.cliffsD(other)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `other` {Histogram} The histogram to compare against.
* Returns: {number} A value between -1.0 and 1.0.

Computes [Cliff's delta][], a non-parametric effect size measure. Returns
the probability that a random value from this histogram exceeds a random
value from `other`, minus the reverse probability. A value of 1 means every
value in this histogram exceeds every value in `other`; -1 means the
opposite; 0 means no tendency in either direction.

### `histogram.cohensD(other)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `other` {Histogram} The histogram to compare against.
* Returns: {number} The effect size.

Computes [Cohen's d][] effect size, the standardized difference between the
means of this histogram and `other`, using the pooled standard deviation.
Positive values indicate this histogram has a higher mean. By convention,
|d| < 0.2 is a small effect, 0.5 is medium, and 0.8 or greater is large.
Both histograms must have at least 2 recorded values; otherwise returns 0.

### `histogram.countAt(value)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `value` {number} The value to query.
* Returns: {number}

Returns the number of recorded values that fall within the equivalent
value range of the given value.

### `histogram.diff(other)`

<!-- YAML
added:
 - v26.11.0
 - v24.23.0
-->

* `other` {Histogram} An earlier snapshot of this histogram.
* Returns: {Histogram}

Returns a new {Histogram} containing the values recorded in this histogram after
`other` was taken. Neither histogram is changed. To get the values recorded
during each interval without calling `reset()`, compute each difference from a
snapshot and keep that snapshot as the baseline for the next interval:

```js
const { monitorEventLoopDelay } = require('node:perf_hooks');

const histogram = monitorEventLoopDelay();
histogram.enable();
let previous = histogram.snapshot();

setInterval(() => {
  const current = histogram.snapshot();
  // After a reset, use everything recorded since the reset.
  const delta = current.resetCount === previous.resetCount ?
    current.diff(previous) : current;
  console.log(delta.percentile(99));
  previous = current;
}, 10_000);
```

The `count`, `exceeds`, and bucket counts of the returned histogram are the
differences between the two histograms. Its `min` and `max` are computed from
the buckets of the difference, it has no EWMA state, and its `resetCount` is
`0`.

This method throws:

* `ERR_INVALID_ARG_VALUE` if `other` has a different `lowest`, `highest`, or
  `figures` configuration.
* `ERR_INVALID_STATE` if values have been removed from this histogram since
  `other` was taken, which is the case when the `resetCount` of the two
  histograms differs.
* `ERR_INVALID_ARG_VALUE` if `other` contains values that are not in this
  histogram, for example because the histograms were passed in the wrong order.

### `histogram.exceeds`

<!-- YAML
added: v11.10.0
-->

* Type: {number}

The number of values that were not recorded because they exceeded the
histogram's highest recordable value.

### `histogram.exceedsBigInt`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* Type: {bigint}

The number of values that were not recorded because they exceeded the
histogram's highest recordable value.

### `histogram.export()`

<!-- YAML
added: v26.9.0
changes:
  - version: v26.11.0
    pr-url: https://github.com/nodejs/node/pull/66098
    description: The output uses format version 2.
-->

* Returns: {Uint8Array}

Serializes the histogram to a [CBOR][]-encoded (RFC 8949) `Uint8Array`
suitable for transmission or persistent storage. The encoding uses a
delta-encoded sparse representation of the bucket counts, so the output size
scales with the number of distinct recorded values rather than the total
bucket count.

The output includes all histogram configuration, bucket data, and EWMA
state (when enabled). It can be reconstructed into a new histogram using
[`perf_hooks.importHistogram()`][].

The CBOR payload is a map with integer keys:

| Key | Type    | Field                                         |
| --- | ------- | --------------------------------------------- |
| 0   | uint    | Format version (currently 2)                  |
| 1   | uint    | Lowest discernible value                      |
| 2   | uint    | Highest trackable value                       |
| 3   | uint    | Significant figures                           |
| 4   | uint    | Total count                                   |
| 5   | uint    | Min value                                     |
| 6   | uint    | Max value                                     |
| 7   | uint    | Normalizing index offset                      |
| 8   | float64 | Conversion ratio                              |
| 9   | uint    | Counts array length                           |
| 10  | array   | Delta-encoded sparse counts `[delta, c, ...]` |
| 11  | map     | EWMA state (omitted when disabled)            |

Any standard CBOR decoder can parse the output.

#### Histogram export format compatibility

[`perf_hooks.importHistogram()`][] accepts every format version that
`histogram.export()` has produced:

* Version 1 was produced by Node.js v26.9.0. Data with a version 1 key, or
  without a version key, is imported with the original semantics: keys
  that are not listed above are rejected.
* Version 2 has the same layout as version 1. Keys that are not recognized
  are ignored, so later versions of Node.js can add fields to version 2
  data without changing the version, and the data remains importable.

Data with any other version is rejected.

When the total count, min, or max value is absent, it is derived from the
bucket counts. A total count that is present must match the bucket counts.

### `histogram.ewmaMean`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The exponentially weighted moving average of recorded values. Only active
when the histogram was created with a `halfLife` option greater than 0.
Returns `0` when EWMA is disabled or no values have been recorded.

### `histogram.ewmaStddev`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* Type: {number}

The exponentially weighted moving standard deviation. Only active when the
histogram was created with a `halfLife` option greater than 0. Returns `0`
when EWMA is disabled or no values have been recorded.

### `histogram.ewmaErrorRate`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* Type: {number}

The EWMA-smoothed probability of a recorded value exceeding the configured
`threshold`. Only active when the histogram was created with both `halfLife`
and `threshold` options. Returns `0` when not enabled or no values have been
recorded.

### `histogram.ksTest(other)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `other` {Histogram} The histogram to compare against.
* Returns: {number} The KS D-statistic, between 0.0 and 1.0.

Computes the Kolmogorov-Smirnov test statistic comparing this histogram's
distribution to `other`. A value of 0 indicates identical distributions;
values close to 1 indicate completely disjoint distributions. Useful for
detecting performance regressions by comparing before/after histograms.

### `histogram.kurtosis`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* Type: {number}

The excess kurtosis of the recorded values. Measures the heaviness of the
distribution's tails relative to a normal distribution. Positive values
indicate heavier tails (more extreme outliers); negative values indicate
lighter tails.

### `histogram.linearBuckets(stepSize)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `stepSize` {number} The width of each linear bucket.
* Returns: {Map} A map of bucket boundary values to counts.

Returns the histogram data rebucketed into linearly-spaced intervals
of `stepSize`. Useful for visualization and export.

### `histogram.logBuckets(firstBucket, base)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `firstBucket` {number} The value of the first bucket boundary.
* `base` {number} The logarithmic base for bucket width growth. Must be > 1.
* Returns: {Map} A map of bucket boundary values to counts.

Returns the histogram data rebucketed into logarithmically-spaced
intervals, where each bucket's width is multiplied by `base`.
Useful for visualization and export.

### `histogram.mannWhitneyTest(other)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `other` {Histogram} The histogram to compare against.
* Returns: {Object}
  * `uStatistic` {number} The Mann-Whitney U statistic.
  * `zScore` {number} The z-score (normal approximation).
  * `pValue` {number} Two-tailed p-value.

Performs a [Mann-Whitney U test][] comparing whether this histogram tends to
produce larger or smaller values than `other`. Unlike `welchTest()`, this is a
non-parametric test that makes no assumptions about the shape of the
distributions. Uses the normal approximation with tie correction for the
p-value.

### `histogram.max`

<!-- YAML
added: v11.10.0
-->

* Type: {number}

The maximum recorded event loop delay.

### `histogram.maxBigInt`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* Type: {bigint}

The maximum recorded event loop delay.

### `histogram.mean`

<!-- YAML
added: v11.10.0
-->

* Type: {number}

The mean of the recorded event loop delays.

### `histogram.meanCI([options])`

<!-- YAML
added:
  - v26.9.0
  - v24.22.0
-->

* `options` {Object}
  * `confidence` {number} The confidence level for the interval, between
    0 and 1 (exclusive). **Default:** `0.95`.
* Returns: {Object}
  * `mean` {number} The mean estimate, equivalent to `histogram.mean`.
  * `lower` {number} The lower bound of the confidence interval.
  * `upper` {number} The upper bound of the confidence interval.

Returns a two-sided confidence interval for the mean using Student's
t-distribution and the sample standard error. A higher confidence level
produces a wider interval. This interval assumes that samples are independent
and approximately normally distributed, although the approximation is robust
for sufficiently large samples.

The result reflects the histogram's configured precision and is calculated
from the values represented by its buckets. With fewer than two recorded
values, `lower` and `upper` are `NaN`. When all recorded values are equal,
`lower` and `upper` equal `mean`.

```js
const { createHistogram } = require('node:perf_hooks');

const h = createHistogram();
for (let i = 1; i <= 100; i++) h.record(i);

const { mean, lower, upper } = h.meanCI();
console.log(`mean=${mean}, 95% CI=[${lower}, ${upper}]`);
```

### `histogram.min`

<!-- YAML
added: v11.10.0
-->

* Type: {number}

The minimum recorded event loop delay.

### `histogram.minBigInt`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* Type: {bigint}

The minimum recorded event loop delay.

### `histogram.percentile(percentile)`

<!-- YAML
added: v11.10.0
-->

* `percentile` {number} A percentile value in the range (0, 100].
* Returns: {number}

Returns the value at the given percentile.

### `histogram.percentileBigInt(percentile)`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* `percentile` {number} A percentile value in the range (0, 100].
* Returns: {bigint}

Returns the value at the given percentile.

### `histogram.percentileCI(percentile[, options])`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `percentile` {number} A percentile value in the range (0, 100].
* `options` {Object}
  * `confidence` {number} The confidence level for the interval, between
    0 and 1 (exclusive). **Default:** `0.95`.
* Returns: {Object}
  * `value` {number} The point estimate (same as `histogram.percentile()`).
  * `lower` {number} The lower bound of the confidence interval.
  * `upper` {number} The upper bound of the confidence interval.

Returns a confidence interval for the given percentile using the exact
binomial method. With fewer samples, the interval will be wider, reflecting
the greater uncertainty in the percentile estimate. Requires at least 2
recorded values; with fewer than 2, `lower` and `upper` will equal `value`.

```js
const { createHistogram } = require('node:perf_hooks');

const h = createHistogram();
for (let i = 0; i < 1000; i++) {
  h.record(Math.floor(Math.random() * 100));
}

const ci = h.percentileCI(99);
console.log(ci.value);  // The p99 point estimate
console.log(ci.lower);  // The lower bound (95% confidence)
console.log(ci.upper);  // The upper bound (95% confidence)
```

### `histogram.percentiles`

<!-- YAML
added: v11.10.0
-->

* Type: {Map}

Returns a `Map` object detailing the accumulated percentile distribution.

### `histogram.percentilesBigInt`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* Type: {Map}

Returns a `Map` object detailing the accumulated percentile distribution.

### `histogram.percentilesAt(percentiles)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `percentiles` {number\[]} An array of percentile values in the range (0, 100].
* Returns: {Map} A map of percentile values to their corresponding histogram
  values.

Returns the values at the specified percentiles, computed in a single
efficient pass over the histogram data. More efficient than calling
`histogram.percentile()` multiple times.

### `histogram.qrde([options])`

<!-- YAML
added:
  - v26.10.0
  - v24.22.0
-->

* `options` {Object}
  * `bins` {number} The number of equal-probability density bins to return.
    Must be between 1 and 1000. Cannot be used with `probabilities`.
    **Default:** `100`.
  * `probabilities` {number\[]} Custom probability boundaries. The array must
    contain between 2 and 1001 strictly increasing values, start with `0`, and
    end with `1`. Cannot be used with `bins`.
  * `dequantize` {string} Controls whether repeated bucket values are spread
    deterministically over their equivalent-value ranges. May be `'none'`,
    `'hdr'`, or `'all'`. **Default:** `'hdr'`.
  * `cache` {boolean} When `true`, retains the expanded histogram snapshot for
    reuse by subsequent calls with `cache: true`. The snapshot is invalidated
    when the histogram is modified. **Default:** `false`.
* Returns: {Promise} Fulfills with an {Object} containing:
  * `probabilities` {Float64Array} The probability boundaries used by the
    estimate.
  * `quantiles` {Float64Array} The quantiles at the probability boundaries.
  * `densities` {Float64Array} The density within each quantile interval.
  * `count` {bigint} The number of values in the histogram snapshot.
  * `bucketCount` {number} The number of occupied HDR buckets.
  * `corrections` {number} The number of non-monotonic floating-point results
    that were clamped to the preceding quantile.
  * `dequantize` {string} The selected dequantization mode.

Returns a quantile-respectful density estimate based on the Harrell-Davis
quantile estimator. By default, `bins` generates equal probability boundaries.
The `probabilities` option can instead focus the estimate on regions such as
p90, p99, p99.9, and p99.99. The density for interval `i` contains probability
mass `probabilities[i + 1] - probabilities[i]`. The histogram is snapshotted
when the method is called. Snapshot expansion and the estimate are calculated
in the libuv thread pool. Highly concentrated beta weights use a second-order
asymptotic approximation to avoid numerical convergence loss at large sample
counts.

Setting `cache` to `true` avoids repeating snapshot capture and expansion when
several estimates are requested from an unchanged histogram. The retained
snapshot uses memory proportional to the number of occupied HDR buckets and is
released when the histogram is next modified.

QRDE temporarily uses approximately one additional HDR count array plus 32
bytes per occupied bucket. With `cache: true`, the expanded 32-byte-per-bucket
snapshot remains allocated. The following estimates use `lowest: 1` and
`highest: Number.MAX_SAFE_INTEGER` and exclude allocator and JavaScript object
overhead:

| `figures` | Histogram | Maximum expanded snapshot | Peak cache-miss QRDE |
| --------- | --------: | ------------------------: | -------------------: |
| 1         |   6.3 KiB |                    25 KiB |               31 KiB |
| 2         |    47 KiB |                   188 KiB |              235 KiB |
| 3         |   352 KiB |                   1.4 MiB |              1.7 MiB |
| 4         |   5.0 MiB |                    20 MiB |               25 MiB |
| 5         |    37 MiB |                   148 MiB |              185 MiB |

The maximum snapshot column assumes every representable bucket is occupied.
Lower `highest` values reduce histogram and temporary copy sizes. Concurrent
calls that miss the cache each require their own temporary copy and expanded
snapshot.

HDR histograms aggregate observations into equivalent-value buckets. The
`'hdr'` dequantization mode models repeated values in buckets wider than one
unit as a continuous uniform distribution over the bucket resolution. This
reduces density artifacts introduced by HDR quantization while preserving
repeated unit-resolution values as point masses. The `'all'` mode also
dequantizes repeated unit-resolution values. Use `'none'` to calculate the
grouped Harrell-Davis estimator using bucket midpoints directly.

An empty histogram returns the requested `probabilities` but produces empty
`quantiles` and `densities` arrays. A non-dequantized interval whose quantile
boundaries are equal has an infinite density.

### `histogram.reset()`

<!-- YAML
added: v11.10.0
-->

Resets the collected histogram data and increments `histogram.resetCount`.

### `histogram.resetCount`

<!-- YAML
added:
 - v26.11.0
 - v24.23.0
-->

* Type: {number}

The number of times values have been removed from this histogram by `reset()`
or, for a {RecordableHistogram}, `subtract()`. A snapshot has the `resetCount`
of its source at the time it was taken, so comparing the `resetCount` of two
snapshots shows whether the source was reset between them. See
[`histogram.diff()`][].

### `histogram.skewness`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* Type: {number}

The skewness of the recorded values. Measures the asymmetry of the
distribution. A positive value indicates a right-skewed distribution
(longer right tail, common for latency data); a negative value
indicates a left-skewed distribution.

### `histogram.snapshot()`

<!-- YAML
added:
 - v26.11.0
 - v24.23.0
-->

* Returns: {Histogram}

Returns a new, independent {Histogram} containing a copy of this histogram's
current state: its configuration, recorded values, `exceeds` count, and EWMA
state. Values recorded into this histogram after this method returns, and later
calls to `reset()`, do not change the returned histogram. This provides a stable
view of a histogram that is still recording, such as an enabled {ELDHistogram}.

Values cannot be recorded into the returned histogram. Taking a snapshot copies
every bucket, so both its time and memory cost depend on the histogram's
`lowest`, `highest`, and `figures` configuration rather than on the number of
recorded values.

```js
const { monitorEventLoopDelay } = require('node:perf_hooks');

const histogram = monitorEventLoopDelay();
histogram.enable();

setTimeout(() => {
  const snapshot = histogram.snapshot();
  console.log(snapshot.percentile(99));
  histogram.disable();
}, 1000);
```

### `histogram.stddev`

<!-- YAML
added: v11.10.0
-->

* Type: {number}

The standard deviation of the recorded event loop delays.

### `histogram.welchTest(other[, options])`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `other` {Histogram} The histogram to compare against.
* `options` {Object}
  * `confidence` {number} Confidence level for the interval, between 0 and 1.
    **Default:** `0.95`.
* Returns: {Object}
  * `tStatistic` {number} The Welch t-statistic.
  * `degreesOfFreedom` {number} Welch-Satterthwaite degrees of freedom.
  * `pValue` {number} Two-tailed p-value.
  * `confidenceInterval` {Object}
    * `lower` {number} Lower bound of the confidence interval on the
      difference of means.
    * `upper` {number} Upper bound.

Performs [Welch's t-test][] comparing the means of this histogram and `other`.
The p-value indicates the probability of observing a difference at least this
extreme under the null hypothesis that the two distributions have the same
mean. Both histograms must have at least 2 recorded values; otherwise the
result has `pValue` 1 and `tStatistic` 0.

## Class: `ELDHistogram extends Histogram`

A `Histogram` that records event loop delay, returned by
[`perf_hooks.monitorEventLoopDelay()`][].

### `histogram.disable()`

<!-- YAML
added: v11.10.0
-->

* Returns: {boolean}

Disables event loop delay sampling. Returns `true` if sampling was
stopped, `false` if it was already stopped.

### `histogram.enable()`

<!-- YAML
added: v11.10.0
-->

* Returns: {boolean}

Enables event loop delay sampling. Returns `true` if sampling was
started, `false` if it was already started.

### `histogram[Symbol.dispose]()`

<!-- YAML
added: v24.2.0
-->

Disables event loop delay sampling when the histogram is disposed.

```js
const { monitorEventLoopDelay } = require('node:perf_hooks');
{
  using hist = monitorEventLoopDelay({ resolution: 20 });
  hist.enable();
  // The histogram will be disabled when the block is exited.
}
```

### Cloning an `ELDHistogram`

{ELDHistogram} instances can be cloned via {MessagePort}. On the receiving end,
the histogram is cloned as a plain {Histogram} object that does not implement
the `enable()` and `disable()` methods.

## Class: `RecordableHistogram extends Histogram`

<!-- YAML
added:
  - v15.9.0
  - v14.18.0
-->

### `histogram.add(other)`

<!-- YAML
added:
  - v17.4.0
  - v16.14.0
-->

* `other` {RecordableHistogram}

Adds the values from `other` to this histogram.

### `histogram.record(val)`

<!-- YAML
added:
  - v15.9.0
  - v14.18.0
changes:
  - version: v26.11.0
    pr-url: https://github.com/nodejs/node/pull/66114
    description: Recording `0` is now supported.
-->

* `val` {number|bigint} The amount to record in the histogram. Must be an
  integer greater than or equal to `0`.

Values smaller than the histogram's `lowest` option, including `0`, might not
be distinguishable from each other.

### `histogram.recordDelta()`

<!-- YAML
added:
  - v15.9.0
  - v14.18.0
-->

Calculates the amount of time (in nanoseconds) that has passed since the
previous call to `recordDelta()` and records that amount in the histogram.

### `histogram.recordCorrected(val, expectedInterval)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
changes:
  - version: v26.11.0
    pr-url: https://github.com/nodejs/node/pull/66114
    description: Recording `0` is now supported.
-->

* `val` {number|bigint} The value to record. Must be an integer greater than or
  equal to `0`.
* `expectedInterval` {number|bigint} The expected recording interval.

Records a value with coordinated omission correction. When a system stall
prevents timely recording, this method backfills intermediate values at
`expectedInterval` steps between the previously recorded value and `val`.
This compensates for measurement gaps that would otherwise underrepresent
latency.

### `histogram.subtract(other)`

<!-- YAML
added:
 - v26.8.0
 - v24.21.0
-->

* `other` {RecordableHistogram}

Subtracts the values of `other` from this histogram. Both histograms should
have compatible configurations. Bucket counts that would become negative
are clamped to zero. Increments `histogram.resetCount`.

## Class: `SlidingWindowHistogram`

<!-- YAML
added:
  - v26.10.0
  - v24.22.0
-->

Records values into a lazily rotated ring of histogram chunks. Instances are
created using [`perf_hooks.createSlidingWindowHistogram()`][] and cannot be
constructed directly. A `SlidingWindowHistogram` does not extend {Histogram};
call `snapshot()` to materialize the current window as a {Histogram}.

`SlidingWindowHistogram` instances cannot be cloned or transferred through a
{MessagePort}.

### `slidingWindowHistogram.record(val)`

<!-- YAML
added:
  - v26.10.0
  - v24.22.0
-->

* `val` {number|bigint} The amount to record. Must be an integer greater than or
  equal to `0`.

Records `val` in the current chunk. For a count-based window, every call that
reaches the native histogram counts toward rotation, including values which
exceed the configured `highest` value.

### `slidingWindowHistogram.reset()`

<!-- YAML
added:
  - v26.10.0
  - v24.22.0
-->

Invalidates all chunks in the current window. Allocated chunks are reset
lazily when reused.

### `slidingWindowHistogram.snapshot()`

<!-- YAML
added:
  - v26.10.0
  - v24.22.0
-->

* Returns: {Histogram}

Materializes the current window as a new, independent {Histogram}. Values
recorded or expired after this method returns do not change the returned
histogram. Materialization allocates one histogram and merges every retained
chunk.

## pprof API

<!-- YAML
added: REPLACEME
-->

> Stability: 1.1 - Active development

The `node:perf_hooks/pprof` module collects wall time profiles of the
JavaScript code running on the current thread, and encodes them in the
[pprof][] format, a common format for profiling data.

```mjs
import { time, encodeSync } from 'node:perf_hooks/pprof';
import { writeFileSync } from 'node:fs';

function fibonacci(n) {
  return n < 2 ? n : fibonacci(n - 1) + fibonacci(n - 2);
}

time.start();
fibonacci(35);
const profile = time.stop();
writeFileSync('wall.pb.gz', encodeSync(profile));
```

```cjs
const { time, encodeSync } = require('node:perf_hooks/pprof');
const { writeFileSync } = require('node:fs');

function fibonacci(n) {
  return n < 2 ? n : fibonacci(n - 1) + fibonacci(n - 2);
}

time.start();
fibonacci(35);
const profile = time.stop();
writeFileSync('wall.pb.gz', encodeSync(profile));
```

The profile can then be viewed with the [`pprof`][pprof] command-line tool
(see [installation instructions][pprof installation]):

```bash
pprof -http=: wall.pb.gz
```

The profiler samples the stack of the thread at a regular interval, using V8's
CPU profiler. Each sample accounts for the wall time elapsed since the previous
one. Time spent idle in the event loop is not reported as wall time, and time
spent in garbage collection is reported under a `Node.js` frame, as
[`pprof.time.constants.GARBAGE_COLLECTION_FUNCTION_NAME`][]. When
`collectCpuTime` is enabled, the CPU time that the thread uses while idle is
reported under an `(idle)` frame, whose samples have no wall time.

Each thread has its own profiler: a profiler started in a [`Worker`][] profiles
that worker. At most one profiler runs at a time on each thread.

External modules that provide the same functionality, like `@datadog/pprof`,
should not be used in conjunction with this API.

### `pprof.time.start([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `intervalMicros` {integer} The average time between samples, in
    microseconds. **Default:** `1000`.
  * `durationMillis` {integer} The expected time between calls to
    [`pprof.time.stop()`][], in milliseconds. It is used to size buffers upfront and
    must not be shorter than `intervalMicros`. **Default:** `60000`.
  * `lineNumbers` {boolean} When `true`, samples are aggregated by line rather
    than by function: the line of a leaf frame is the line that was running,
    and the line of other frames is the line of the call they made.
    **Default:** `false`.
  * `collectCpuTime` {boolean} When `true`, profiles also report the CPU time
    of the thread, as a `cpu` sample type. Profiles collected on the main
    thread additionally report the CPU time of the threads that do not run
    JavaScript, as [`pprof.time.constants.NON_JS_THREADS_FUNCTION_NAME`][]. Not
    supported on Windows, nor with `lineNumbers`. **Default:** `false`.
  * `workaroundV8Bug` {boolean} When `true`, works around a V8 bug that can
    make the profiler stop collecting samples when it is restarted. Has no
    effect on Windows. **Default:** `true`.

Starts profiling the current thread.

Throws an `ERR_INVALID_STATE` error if the profiler is already started.

### `pprof.time.stop([restart])`

<!-- YAML
added: REPLACEME
-->

* `restart` {boolean} When `true`, a new profile starts immediately, with the
  same options, so that no sample is lost between consecutive profiles.
  **Default:** `false`.
* Returns: {pprof.Profile}

Stops the current profile, and returns it.

The profile is processed after the next profile starts, so that the cost of
processing it is accounted for in the next profile.

If the next profile cannot be started, the current profile is still returned,
and the profiler is stopped: [`pprof.time.isStarted()`][] returns `false`.

Throws an `ERR_INVALID_STATE` error if the profiler is not started.

### `pprof.time.profile([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object} The options of [`pprof.time.start()`][], and:
  * `signal` {AbortSignal} Stops profiling, without returning a profile.
* Returns: {Promise} Fulfills with a {pprof.Profile}.

Profiles the current thread for `options.durationMillis` milliseconds.

The profile only contains the work that the thread does while the returned
promise is pending, such as handling requests, since time spent idle in the
event loop is not reported.

If [`pprof.time.stop()`][] stops the profiler without restarting it before
`options.durationMillis` elapses, the returned promise rejects with
[`ERR_INVALID_STATE`][], and a profiler started in the meantime keeps running.

```mjs
import { createServer } from 'node:http';
import { writeFileSync } from 'node:fs';
import { time, encodeSync } from 'node:perf_hooks/pprof';

function fibonacci(n) {
  return n < 2 ? n : fibonacci(n - 1) + fibonacci(n - 2);
}

createServer((req, res) => {
  res.end(`${fibonacci(25)}\n`);
}).listen(8080);

// Profile the requests that the server handles in the next 10 seconds.
const profile = await time.profile({ durationMillis: 10_000 });
writeFileSync('wall.pb.gz', encodeSync(profile));
```

```cjs
const { createServer } = require('node:http');
const { writeFileSync } = require('node:fs');
const { time, encodeSync } = require('node:perf_hooks/pprof');

function fibonacci(n) {
  return n < 2 ? n : fibonacci(n - 1) + fibonacci(n - 2);
}

createServer((req, res) => {
  res.end(`${fibonacci(25)}\n`);
}).listen(8080);

// Profile the requests that the server handles in the next 10 seconds.
time.profile({ durationMillis: 10_000 }).then((profile) => {
  writeFileSync('wall.pb.gz', encodeSync(profile));
});
```

### `pprof.time.isStarted()`

<!-- YAML
added: REPLACEME
-->

* Returns: {boolean}

Returns whether the profiler is started on the current thread.

### `pprof.time.v8ProfilerStuckEventLoopDetected()`

<!-- YAML
added: REPLACEME
-->

* Returns: {integer}

Returns whether V8's CPU profiler was found to be stuck, and no longer
collecting samples, the last time that [`pprof.time.stop(true)`][] restarted
the profiler: `0` if it was not, `1` if it possibly was, or `2` if it certainly
was.

When V8's CPU profiler is found to be stuck, possibly or certainly, the
profiler recovers on its own: it discards V8's CPU profiler and creates a new
one before starting the next profile.

Always returns `0` after the profiler is stopped without being restarted.

### `pprof.time.constants`

<!-- YAML
added: REPLACEME
-->

* {Object}
  * `GARBAGE_COLLECTION_FUNCTION_NAME` {string} The name of the frame under
    which garbage collection is reported: `'Garbage Collection'`.
  * `NON_JS_THREADS_FUNCTION_NAME` {string} The name of the frame under which
    the CPU time of the threads that do not run JavaScript is reported:
    `'Non JS threads activity'`.

Both frames are children of a `Node.js` frame.

### `pprof.encode(profile)`

<!-- YAML
added: REPLACEME
-->

* `profile` {pprof.Profile}
* Returns: {Promise} Fulfills with a {Buffer}.

Encodes a profile as a gzip-compressed pprof protobuf message, yielding to the
event loop while encoding. The profile must not be modified until the returned
promise settles.

### `pprof.encodeSync(profile)`

<!-- YAML
added: REPLACEME
-->

* `profile` {pprof.Profile}
* Returns: {Buffer}

Encodes a profile as a gzip-compressed pprof protobuf message.

### Class: `pprof.Profile`

<!-- YAML
added: REPLACEME
-->

A profile returned by [`pprof.time.stop()`][] and [`pprof.time.profile()`][].

Its structure follows the `Profile` message defined in pprof's
[`profile.proto`][]: each field of the message is a property of the object,
named in camel case, such as `sampleType`, `sample`, `location`, `function`,
`stringTable`, `timeNanos`, `durationNanos`, `periodType` and `period`.

`timeNanos` is the time at which the profile started, in nanoseconds since the
Unix epoch.

#### `profile.encode()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Buffer}

Encodes the profile as an uncompressed pprof protobuf message.

#### `profile.encodeAsync()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Promise} Fulfills with a {Buffer}.

Encodes the profile as an uncompressed pprof protobuf message, yielding to the
event loop while encoding. The profile must not be modified until the returned
promise settles.

### Caveats

On POSIX systems, when `workaroundV8Bug` or `collectCpuTime` is enabled, the
profiler installs its own `SIGPROF` signal handler, which runs before V8's
sampler handles the signal. Using other `SIGPROF` handlers at the same time,
such as a `process.on('SIGPROF')` listener, is not supported.

V8 only records the source positions that attribute samples to inlined
functions for code compiled while a CPU profiler exists. Samples of functions
that were inlined into code optimized before the profiler started are
attributed to the function they were inlined into.

When `collectCpuTime` is enabled, CPU time is attributed to samples using a
buffer sized after `durationMillis`. Samples taken after the buffer fills up,
because [`pprof.time.stop()`][] was called later than expected, are dropped.

## Histogram analysis examples

The `Histogram` class provides statistical analysis methods useful for
performance monitoring, SLO enforcement, and regression detection.

### Distribution shape analysis

```js
const { createHistogram } = require('node:perf_hooks');

const h = createHistogram();

// Simulate a right-skewed latency distribution
for (let i = 0; i < 1000; i++) {
  h.record(Math.ceil(Math.random() * 100));
}
// Add some outliers
for (let i = 0; i < 10; i++) {
  h.record(500 + Math.ceil(Math.random() * 500));
}

console.log('Skewness:', h.skewness.toFixed(4));  // Positive = right-skewed
console.log('Kurtosis:', h.kurtosis.toFixed(4));  // Positive = heavy tails
```

### SLO monitoring with CDF

```js
const { createHistogram } = require('node:perf_hooks');

const latency = createHistogram();

// Record request latencies (in nanoseconds)...

// "What fraction of requests complete within 100ms?"
const withinSLO = latency.cdf(100_000_000);
console.log(`${(withinSLO * 100).toFixed(1)}% of requests within SLO`);

// "What fraction of requests exceed 500ms?"
const violating = latency.ccdf(500_000_000);
console.log(`${(violating * 100).toFixed(1)}% of requests violating SLO`);
```

### SLO burn rate monitoring

```js
const { createHistogram } = require('node:perf_hooks');

// Track latency with EWMA (half-life 100 samples) and a 200ms SLO threshold
const latency = createHistogram({
  halfLife: 100,
  threshold: 200_000_000,  // 200ms in nanoseconds
});

// Record request latencies...

// Smoothed error rate: probability of exceeding the threshold
console.log(`Error rate: ${(latency.ewmaErrorRate * 100).toFixed(2)}%`);

// Burn rate against a 99.9% SLO
// >1 means the error budget is depleting faster than allowed
const rate = latency.burnRate(0.999);
console.log(`Burn rate: ${rate.toFixed(2)}x`);

// EWMA mean and stddev track the smoothed latency
console.log(`EWMA latency: ${latency.ewmaMean.toFixed(0)}ns`);
console.log(`EWMA stddev:  ${latency.ewmaStddev.toFixed(0)}ns`);
```

### Regression detection with KS test

```js
const { createHistogram } = require('node:perf_hooks');

const baseline = createHistogram();
const current = createHistogram();

// Record baseline and current latencies...

// D-statistic: 0 = identical, 1 = completely different
const d = baseline.ksTest(current);
if (d > 0.1) {
  console.log(`Possible regression detected (D=${d.toFixed(4)})`);
}
```

### Batch percentile queries

```js
const { createHistogram } = require('node:perf_hooks');

const h = createHistogram();
// Record values...

// Efficiently query common monitoring percentiles in one pass
const p = h.percentilesAt([50, 75, 90, 95, 99, 99.9]);
console.log('p50:', p.get(50));
console.log('p99:', p.get(99));
```

### Snapshot diffing with subtract

```js
const { createHistogram } = require('node:perf_hooks');

const total = createHistogram();
const snapshot = createHistogram();

// Record values into total...
// Periodically snapshot for "last interval" analysis:
snapshot.add(total);

// Later, take a new snapshot and diff:
const newSnapshot = createHistogram();
newSnapshot.add(total);
newSnapshot.subtract(snapshot);
// newSnapshot now contains only the values recorded since the last snapshot
console.log('Recent p99:', newSnapshot.percentile(99));
```

### Benchmark comparison with Welch's t-test

```js
const { createHistogram } = require('node:perf_hooks');

const baseline = createHistogram();
const candidate = createHistogram();

// Record operation rates from the old and new builds...

const result = baseline.welchTest(candidate);
const improvement = ((candidate.mean - baseline.mean) / baseline.mean * 100);

console.log(`Improvement: ${improvement.toFixed(2)}%`);
console.log(`p-value: ${result.pValue.toFixed(6)}`);
console.log(`95% CI: [${result.confidenceInterval.lower.toFixed(2)}, ` +
            `${result.confidenceInterval.upper.toFixed(2)}]`);

if (result.pValue < 0.05) {
  const d = baseline.cohensD(candidate);
  console.log(`Statistically significant (Cohen's d = ${d.toFixed(4)})`);
}
```

### Effect size with Cliff's delta

```js
const { createHistogram } = require('node:perf_hooks');

const before = createHistogram();
const after = createHistogram();

// Record latencies before and after a change...

const delta = before.cliffsD(after);
// A delta > 0: before tends to produce larger values (improvement)
// A delta < 0: after tends to produce larger values (regression)
console.log(`Cliff's delta: ${delta.toFixed(4)}`);
```

## Examples

### Measuring the duration of async operations

The following example uses the [Async Hooks][] and Performance APIs to measure
the actual duration of a Timeout operation (including the amount of time it took
to execute the callback).

```mjs
import { createHook } from 'node:async_hooks';
import { performance, PerformanceObserver } from 'node:perf_hooks';

const set = new Set();
const hook = createHook({
  init(id, type) {
    if (type === 'Timeout') {
      performance.mark(`Timeout-${id}-Init`);
      set.add(id);
    }
  },
  destroy(id) {
    if (set.has(id)) {
      set.delete(id);
      performance.mark(`Timeout-${id}-Destroy`);
      performance.measure(`Timeout-${id}`,
                          `Timeout-${id}-Init`,
                          `Timeout-${id}-Destroy`);
    }
  },
});
hook.enable();

const obs = new PerformanceObserver((list, observer) => {
  console.log(list.getEntries()[0]);
  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ entryTypes: ['measure'], buffered: true });

setTimeout(() => {}, 1000);
```

```cjs
const async_hooks = require('node:async_hooks');
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');

const set = new Set();
const hook = async_hooks.createHook({
  init(id, type) {
    if (type === 'Timeout') {
      performance.mark(`Timeout-${id}-Init`);
      set.add(id);
    }
  },
  destroy(id) {
    if (set.has(id)) {
      set.delete(id);
      performance.mark(`Timeout-${id}-Destroy`);
      performance.measure(`Timeout-${id}`,
                          `Timeout-${id}-Init`,
                          `Timeout-${id}-Destroy`);
    }
  },
});
hook.enable();

const obs = new PerformanceObserver((list, observer) => {
  console.log(list.getEntries()[0]);
  performance.clearMarks();
  performance.clearMeasures();
  observer.disconnect();
});
obs.observe({ entryTypes: ['measure'] });

setTimeout(() => {}, 1000);
```

### Measuring how long it takes to load dependencies

The following example measures the duration of `require()` operations to load
dependencies:

```mjs
import { performance, PerformanceObserver } from 'node:perf_hooks';

// Activate the observer
const obs = new PerformanceObserver((list) => {
  const entries = list.getEntries();
  entries.forEach((entry) => {
    console.log(`import('${entry[0]}')`, entry.duration);
  });
  performance.clearMarks();
  performance.clearMeasures();
  obs.disconnect();
});
obs.observe({ entryTypes: ['function'], buffered: true });

const timedImport = performance.timerify(async (module) => {
  return await import(module);
});

await timedImport('some-module');
```

<!-- eslint-disable no-global-assign -->

```cjs
const {
  performance,
  PerformanceObserver,
} = require('node:perf_hooks');
const mod = require('node:module');

// Monkey patch the require function
mod.Module.prototype.require =
  performance.timerify(mod.Module.prototype.require);
require = performance.timerify(require);

// Activate the observer
const obs = new PerformanceObserver((list) => {
  const entries = list.getEntries();
  entries.forEach((entry) => {
    console.log(`require('${entry[0]}')`, entry.duration);
  });
  performance.clearMarks();
  performance.clearMeasures();
  obs.disconnect();
});
obs.observe({ entryTypes: ['function'] });

require('some-module');
```

### Measuring how long one HTTP round-trip takes

The following example is used to trace the time spent by HTTP client
(`OutgoingMessage`) and HTTP request (`IncomingMessage`). For HTTP client,
it means the time interval between starting the request and receiving the
response, and for HTTP request, it means the time interval between receiving
the request and sending the response:

```mjs
import { PerformanceObserver } from 'node:perf_hooks';
import { createServer, get } from 'node:http';

const obs = new PerformanceObserver((items) => {
  items.getEntries().forEach((item) => {
    console.log(item);
  });
});

obs.observe({ entryTypes: ['http'] });

const PORT = 8080;

createServer((req, res) => {
  res.end('ok');
}).listen(PORT, () => {
  get(`http://127.0.0.1:${PORT}`);
});
```

```cjs
const { PerformanceObserver } = require('node:perf_hooks');
const http = require('node:http');

const obs = new PerformanceObserver((items) => {
  items.getEntries().forEach((item) => {
    console.log(item);
  });
});

obs.observe({ entryTypes: ['http'] });

const PORT = 8080;

http.createServer((req, res) => {
  res.end('ok');
}).listen(PORT, () => {
  http.get(`http://127.0.0.1:${PORT}`);
});
```

### Measuring how long the `net.connect` (only for TCP) takes when the connection is successful

```mjs
import { PerformanceObserver } from 'node:perf_hooks';
import { connect, createServer } from 'node:net';

const obs = new PerformanceObserver((items) => {
  items.getEntries().forEach((item) => {
    console.log(item);
  });
});
obs.observe({ entryTypes: ['net'] });
const PORT = 8080;
createServer((socket) => {
  socket.destroy();
}).listen(PORT, () => {
  connect(PORT);
});
```

```cjs
const { PerformanceObserver } = require('node:perf_hooks');
const net = require('node:net');
const obs = new PerformanceObserver((items) => {
  items.getEntries().forEach((item) => {
    console.log(item);
  });
});
obs.observe({ entryTypes: ['net'] });
const PORT = 8080;
net.createServer((socket) => {
  socket.destroy();
}).listen(PORT, () => {
  net.connect(PORT);
});
```

### Measuring how long the DNS takes when the request is successful

```mjs
import { PerformanceObserver } from 'node:perf_hooks';
import { lookup, promises } from 'node:dns';

const obs = new PerformanceObserver((items) => {
  items.getEntries().forEach((item) => {
    console.log(item);
  });
});
obs.observe({ entryTypes: ['dns'] });
lookup('localhost', () => {});
promises.resolve('localhost');
```

```cjs
const { PerformanceObserver } = require('node:perf_hooks');
const dns = require('node:dns');
const obs = new PerformanceObserver((items) => {
  items.getEntries().forEach((item) => {
    console.log(item);
  });
});
obs.observe({ entryTypes: ['dns'] });
dns.lookup('localhost', () => {});
dns.promises.resolve('localhost');
```

[Async Hooks]: async_hooks.md
[CBOR]: https://www.rfc-editor.org/rfc/rfc8949
[Cliff's delta]: https://en.wikipedia.org/wiki/Effect_size#Cliff's_delta
[Cohen's d]: https://en.wikipedia.org/wiki/Effect_size#Cohen's_d
[Fetch Response Body Info]: https://fetch.spec.whatwg.org/#response-body-info
[Fetch Timing Info]: https://fetch.spec.whatwg.org/#fetch-timing-info
[High Resolution Time]: https://www.w3.org/TR/hr-time-2
[Mann-Whitney U test]: https://en.wikipedia.org/wiki/Mann%E2%80%93Whitney_U_test
[Performance Timeline]: https://w3c.github.io/performance-timeline/
[Resource Timing]: https://www.w3.org/TR/resource-timing-2/
[User Timing]: https://www.w3.org/TR/user-timing/
[Web Performance APIs]: https://w3c.github.io/perf-timing-primer/
[Welch's t-test]: https://en.wikipedia.org/wiki/Welch%27s_t-test
[Worker threads]: worker_threads.md#worker-threads
[`'exit'`]: process.md#event-exit
[`ERR_INVALID_STATE`]: errors.md#err_invalid_state
[`Worker`]: worker_threads.md#class-worker
[`child_process.spawnSync()`]: child_process.md#child_processspawnsynccommand-args-options
[`histogram.diff()`]: #histogramdiffother
[`histogram.exceeds`]: #histogramexceeds
[`histogram.export()`]: #histogramexport
[`node:perf_hooks/pprof`]: #pprof-api
[`perf_hooks.createHistogram()`]: #perf_hookscreatehistogramoptions
[`perf_hooks.createSlidingWindowHistogram()`]: #perf_hookscreateslidingwindowhistogramoptions
[`perf_hooks.eventLoopUtilization()`]: #perf_hookseventlooputilizationutilization1-utilization2
[`perf_hooks.importHistogram()`]: #perf_hooksimporthistogramdata
[`perf_hooks.monitorEventLoopDelay()`]: #perf_hooksmonitoreventloopdelayoptions
[`perf_hooks.timerify()`]: #perf_hookstimerifyfn-options
[`performanceNodeTiming.uvMetricsInfoBigInt`]: #performancenodetiminguvmetricsinfobigint
[`performanceNodeTiming.uvMetricsInfo`]: #performancenodetiminguvmetricsinfo
[`pprof.time.constants.GARBAGE_COLLECTION_FUNCTION_NAME`]: #pproftimeconstants
[`pprof.time.constants.NON_JS_THREADS_FUNCTION_NAME`]: #pproftimeconstants
[`pprof.time.isStarted()`]: #pproftimeisstarted
[`pprof.time.profile()`]: #pproftimeprofileoptions
[`pprof.time.start()`]: #pproftimestartoptions
[`pprof.time.stop()`]: #pproftimestoprestart
[`pprof.time.stop(true)`]: #pproftimestoprestart
[`process.hrtime()`]: process.md#processhrtimetime
[`profile.proto`]: https://github.com/google/pprof/blob/084b33a85f63291f0513dc6a6284e5dfa66c8e3a/proto/profile.proto
[`timeOrigin`]: https://w3c.github.io/hr-time/#dom-performance-timeorigin
[`window.performance.toJSON`]: https://developer.mozilla.org/en-US/docs/Web/API/Performance/toJSON
[`window.performance`]: https://developer.mozilla.org/en-US/docs/Web/API/Window/performance
[histogram export format compatibility]: #histogram-export-format-compatibility
[pprof]: https://github.com/google/pprof/tree/084b33a85f63291f0513dc6a6284e5dfa66c8e3a
[pprof installation]: https://github.com/google/pprof/blob/084b33a85f63291f0513dc6a6284e5dfa66c8e3a/README.md#building-pprof
