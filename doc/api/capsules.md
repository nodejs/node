# Capsules

<!-- introduced_in=REPLACEME -->

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/capsules.js -->

The `node:capsules` module provides an implementation of the WebTransport
capsule protocol over HTTP/2, HTTP/3, TCP sockets, and WebSockets.
To access it, start Node.js with the `--experimental-capsules` option and:

```mjs
import capsules from 'node:capsules';
```

```cjs
const capsules = require('node:capsules');
```

The module is only available under the `node:` scheme.

## Overview

The `capsules` module multiplexes WebTransport sessions (bidirectional and
unidirectional streams, flow control, stream prioritization, datagrams, and
session teardown) over a single reliable byte stream or WebSocket connection
using RFC 9297 capsules.

Its session and stream classes are designed to mirror the `node:quic`
[`QuicSession`][] and [`QuicStream`][] interfaces so that higher-level
WebTransport implementations can run interchangeably over native QUIC/HTTP/3,
HTTP/2 Extended CONNECT streams, HTTP/3 capsule streams, or WebSocket fallback
connections.

### Relevant RFCs and specifications

The WebTransport capsule protocol and its transport mappings are defined by
the following IETF RFCs and Internet-Drafts:

**Capsule protocol and HTTP framing:**

* [RFC 9297][] — HTTP Datagrams and the Capsule Protocol
* [RFC 8441][] — Bootstrapping WebSockets with HTTP/2
* [RFC 9220][] — Bootstrapping WebSockets with HTTP/3

**WebTransport specifications:**

* [`draft-ietf-webtrans-overview`][] — The WebTransport Protocol Framework
* [`draft-ietf-webtrans-http2`][] — WebTransport over HTTP/2
* [`draft-ietf-webtrans-http3`][] — WebTransport over HTTP/3
* [`draft-richter-webtransport-websocket-06`][] — WebTransport over WebSocket

## Architecture

The `capsules` module is built around three core components:

* [`capsules.createCapsuleWebtransportSession()`][]: factory function that
  wraps an underlying [`Http2Stream`][], [`net.Socket`][], [`QuicStream`][],
  or [`WebSocket`][] in a capsule or WebSocket-framed WebTransport session.
* [`CapsuleWebTransportSession`][]: represents a multiplexed WebTransport
  session. Exposes stream creation, datagram sending, session lifecycle
  callbacks, flow control, and session statistics.
* [`CapsuleWebTransportStream`][]: represents a bidirectional or unidirectional
  stream multiplexed inside a `CapsuleWebTransportSession`. Implements
  `Symbol.asyncIterator` for reading `Uint8Array[]` batches and exposes a
  `node:stream/iter`-compatible [`stream.writer`][] for writing.

### Transport modes

* **HTTP/2 and HTTP/3 capsule mode** (`iswebsocket: false`, default):
  Encodes WebTransport streams, flow-control updates, datagrams, and session
  closure as length-prefixed capsules (`draft-ietf-webtrans-http2` /
  [RFC 9297][]) on an [`Http2Stream`][], [`net.Socket`][], or [`QuicStream`][].
  Initial flow-control and stream limits should be supplied via
  `options.remoteSettings` when negotiated via HTTP/2 `SETTINGS`.
* **WebSocket server mode** (`iswebsocket: true`, `isclient: false`):
  Uses WebSocket framing compatible with
  [`draft-richter-webtransport-websocket-06`][] on a server-side
  [`Http2Stream`][] or [`net.Socket`][], allowing browsers without native
  WebTransport to connect using standard WebSockets.
  E.g. package `@fails-components/webtransport` provides a pony/polyfill in the
  upcoming version 2.0 (see the `nodenative` branch for a development version).
* **WebSocket client mode** (`options.ws`):
  Wraps a WHATWG [`WebSocket`][] instance compatible with browser clients.

## `capsules.createCapsuleWebtransportSession(options)`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `ws` {WebSocket} A WHATWG [`WebSocket`][] instance compatible with the
    browser `WebSocket` interface. Mutually exclusive with `options.stream`.
  * `stream` {http2.Http2Stream|net.Socket|quic.QuicStream} Underlying stream
    carrying the capsule or WebSocket framing. Mutually exclusive with
    `options.ws`.
  * `isclient` {boolean} Indicates whether this endpoint is the client side of
    the session. **Required.**
  * `iswebsocket` {boolean} When `true`, uses WebSocket framing
    ([`draft-richter-webtransport-websocket-06`][]) instead of raw capsule
    syntax ([`draft-ietf-webtrans-http2`][]) so WebTransport can be polyfilled.
    **Default:** `false`.
  * `streamFlowControlWindow` {bigint|number} Initial stream flow-control
    receive window size in bytes signaled to the peer. **Default:** `16384`
    (16 KiB) for `ws` (or derived from `remoteSettings` for `stream`).
  * `maxStreamFlowControlWindow` {bigint|number} Maximum stream flow-control
    receive window size in bytes when auto-tuning. **Default:** `6291456`
    (6 MiB).
  * `shouldAutoTuneStreamReceiveWindow` {boolean} Whether each stream's flow
    controller auto-tunes its receive window. **Default:** `true`.
  * `maxBidirectionalIncomingStreams` {bigint|number} Maximum number of
    concurrent incoming bidirectional streams advertised to the peer.
    **Default:** `100`.
  * `maxUnidirectionalIncomingStreams` {bigint|number} Maximum number of
    concurrent incoming unidirectional streams advertised to the peer.
    **Default:** `100`.
  * `sessionFlowControlWindow` {bigint|number} Initial session-level
    flow-control receive window size in bytes signaled to the peer.
    **Default:** `16384` (16 KiB).
  * `shouldAutoTuneSessionReceiveWindow` {boolean} Whether the session flow
    controller auto-tunes its receive window. **Default:** `true`.
  * `maxSessionFlowControlWindow` {bigint|number} Maximum session flow-control
    receive window size in bytes when auto-tuning. **Default:** `15728640`
    (15 MiB).
  * `installCloseHandlers` {Function} Optional callback invoked with the
    internal session controller (`(controller) => void`) so callers can install
    external close handlers for the capsule stream.
  * `remoteSettings` {Object} Remote HTTP/2 settings object (with a
    `customSettings` map keyed by the `SETTINGS_WT_*` constants) used to
    initialize send-side flow-control windows and stream limits. Should always
    be provided when the transport negotiates `SETTINGS`.
  * `head` {Uint8Array} Optional initial bytes already received on `stream`
    before capsule parsing begins.
* Returns: {CapsuleWebTransportSession}

Creates a new [`CapsuleWebTransportSession`][] backed by either a
[`WebSocket`][] (`options.ws`) or a stream (`options.stream`). Exactly one of
`options.ws` or `options.stream` must be provided.

```mjs
import { createCapsuleWebtransportSession } from 'node:capsules';

const wtSession = createCapsuleWebtransportSession({
  stream: h2Stream,
  isclient: false,
  remoteSettings: h2Stream.session.remoteSettings,
});

wtSession.onstream = async (stream) => {
  for await (const chunks of stream) {
    // Process incoming Uint8Array[] chunks
  }
};
```

```cjs
const { createCapsuleWebtransportSession } = require('node:capsules');

const wtSession = createCapsuleWebtransportSession({
  stream: h2Stream,
  isclient: false,
  remoteSettings: h2Stream.session.remoteSettings,
});

wtSession.onstream = async (stream) => {
  for await (const chunks of stream) {
    // Process incoming Uint8Array[] chunks
  }
};
```

## HTTP/2 WebTransport settings constants

<!-- YAML
added: REPLACEME
-->

These constants correspond to the HTTP/2 `SETTINGS` parameter identifiers
defined by [`draft-ietf-webtrans-http2`][] for configuring custom settings on
`node:http2` sessions (via `customSettings` and `remoteCustomSettings`):

### `capsules.SETTINGS_WT_ENABLED`

* Type: {number} `0x2b67`

Signals support for WebTransport over HTTP/2.

### `capsules.SETTINGS_WT_INITIAL_MAX_DATA`

* Type: {number} `0x2b61`

Initial session-level flow-control data limit.

### `capsules.SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI`

* Type: {number} `0x2b62`

Initial per-stream flow-control data limit for unidirectional streams.

### `capsules.SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL`

* Type: {number} `0x2b63`

Initial per-stream flow-control data limit for locally initiated bidirectional
streams.

### `capsules.SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE`

* Type: {number} `0x2b66`

Initial per-stream flow-control data limit for remotely initiated bidirectional
streams.

### `capsules.SETTINGS_WT_INITIAL_MAX_STREAMS_UNI`

* Type: {number} `0x2b64`

Initial maximum number of concurrent unidirectional streams.

### `capsules.SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI`

* Type: {number} `0x2b65`

Initial maximum number of concurrent bidirectional streams.

### `capsules.SETTINGS_WT_SET`

* Type: {number\[]}

Array containing all seven `SETTINGS_WT_*` setting identifiers, suitable for
passing to `node:http2`'s `remoteCustomSettings` option.

## `capsules.supportedVersions`

<!-- YAML
added: REPLACEME
-->

* Type: {string\[]}

List of supported WebTransport-over-WebSocket draft subprotocol version
identifiers (`['kDraft1', 'kDraft2']`) defined by
[`draft-richter-webtransport-websocket-06`][].

## Class: `CapsuleWebTransportSession`

<!-- YAML
added: REPLACEME
-->

Represents a WebTransport session multiplexed over capsules. Instances are
created by [`capsules.createCapsuleWebtransportSession()`][].

### `session.closed`

<!-- YAML
added: REPLACEME
-->

* Type: {Promise}

A promise that fulfills when the session has been closed.

### `session.id`

<!-- YAML
added: REPLACEME
-->

* Type: {null}

Always `null` for capsule sessions (provided for interface compatibility with
[`QuicStream`][] control streams). Read only.

### `session.connection`

<!-- YAML
added: REPLACEME
-->

* Type: {Object}
  * `remoteTransportParams` {Object}
    * `maxDatagramFrameSize` {bigint} Maximum datagram payload size in bytes
      supported by this capsule session (`16384n`).

Exposes connection-like transport parameters for interface compatibility with
[`Http3Session`][]. Read only.

### `session.stats`

<!-- YAML
added: REPLACEME
-->

* Type: {Object}
  * `bytesReceived` {bigint} Total session payload bytes consumed.
  * `bytesSent` {bigint} Total session payload bytes sent.
  * `smoothedRtt` {bigint} Smoothed round-trip time estimate in milliseconds.
  * `datagramsLost` {bigint} Number of lost datagrams (`0n` on reliable
    capsule transports).
  * `minRtt` {bigint} Minimum observed RTT (`0n`).
  * `rttVar` {bigint} RTT variance (`0n`).

Current session statistics. Read only.

### `session.ondatagram`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when an incoming `DATAGRAM` capsule is received from the peer.
Receives `(datagram)` where `datagram` is a {Uint8Array}, with `this` bound to
the session. Read/write.

### `session.onerror`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when a session error occurs. Receives `(error)` with `this`
bound to the session. Read/write.

### `session.ongoaway`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when the peer sends a `WT_DRAIN_SESSION` (GOAWAY) capsule.
Called with `this` bound to the session. Read/write.

### `session.onstream`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when the peer opens a new bidirectional or unidirectional
stream. Receives `(stream)` where `stream` is a [`CapsuleWebTransportStream`][],
with `this` bound to the session. Read/write.

### `session.onwtsessionclose`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when a `WT_CLOSE_SESSION` capsule is received or the
underlying capsule stream closes. Receives `(code, reason)` where `code` is a
{number} and `reason` is a {string|undefined}, with `this` bound to the
session. Read/write.

### `session.close([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `code` {bigint|number} Application or transport error code.
    **Default:** `0`.
  * `type` {string} Either `'transport'` or `'application'`.
    **Default:** `'transport'`.
  * `reason` {string} Optional human-readable close reason.

Closes the session by sending a `WT_CLOSE_SESSION` capsule and closing the
underlying stream. If the session is already closed, this is a no-op.

### `session.closeWebtransportSessionStream([code[, msg]])`

<!-- YAML
added: REPLACEME
-->

* `code` {number|undefined} Optional error code. **Default:** `0`.
* `msg` {string|undefined} Optional error message (truncated to 1024 bytes).

Sends a `WT_CLOSE_SESSION` capsule, rejects any pending datagram promises,
closes the underlying stream, and resolves [`session.closed`][].

### `session.createBidirectionalStream([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `sendGroupId` {bigint} Send group identifier for stream prioritization.
    **Default:** `0n`.
  * `sendOrder` {number} Integer send order priority within the send group.
    **Default:** `0`.
  * `incremental` {boolean} Whether stream data may be interleaved.
    **Default:** `false`.
  * `waitUntilAvailable` {boolean} When `true`, queues the stream in a pending
    state if the peer's bidirectional stream limit has been reached; when
    `false`, throws `ERR_CAPSULE_WEBTRANSPORT_OPEN_STREAM_FAILED` if no stream
    ID is currently available. **Default:** `true`.
  * `webtransportSession` {CapsuleWebTransportSession} Must reference `this`
    session.
  * `budget` {number} Optional outbound write budget.
* Returns: {CapsuleWebTransportStream}

Creates a new outgoing bidirectional [`CapsuleWebTransportStream`][]. If the
stream cannot be opened immediately due to stream limits and
`waitUntilAvailable` is `true`, the returned stream starts in a pending state
(`stream.pending === true`) until a `WT_MAX_STREAMS_BIDI` update arrives.

### `session.createUnidirectionalStream([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `sendGroupId` {bigint} Send group identifier for stream prioritization.
    **Default:** `0n`.
  * `sendOrder` {number} Integer send order priority within the send group.
    **Default:** `0`.
  * `incremental` {boolean} Whether stream data may be interleaved.
    **Default:** `false`.
  * `waitUntilAvailable` {boolean} When `true`, queues the stream in a pending
    state if the peer's unidirectional stream limit has been reached; when
    `false`, throws `ERR_CAPSULE_WEBTRANSPORT_OPEN_STREAM_FAILED`.
    **Default:** `true`.
  * `webtransportSession` {CapsuleWebTransportSession} Must reference `this`
    session.
  * `budget` {number} Optional outbound write budget.
* Returns: {CapsuleWebTransportStream}

Creates a new outgoing unidirectional [`CapsuleWebTransportStream`][].

### `session.sendDatagram(datagram)`

<!-- YAML
added: REPLACEME
-->

* `datagram` {Uint8Array} Payload to send inside a `DATAGRAM` capsule.
* Returns: {Promise} Fulfills with the {bigint} datagram ID, or `0n` if the
  payload exceeds `connection.remoteTransportParams.maxDatagramFrameSize`.

Sends a datagram encapsulated as a `DATAGRAM` capsule on the session stream. If
the underlying stream is currently backpressured, the datagram is queued and
the returned promise resolves once it is written.

## Class: `CapsuleWebTransportStream`

<!-- YAML
added: REPLACEME
-->

Represents a bidirectional or unidirectional WebTransport stream multiplexed
inside a [`CapsuleWebTransportSession`][].

### `stream.direction`

<!-- YAML
added: REPLACEME
-->

* Type: {string} Either `'bidi'` or `'uni'`.

The directionality of the stream. Read only.

### `stream.id`

<!-- YAML
added: REPLACEME
-->

* Type: {bigint|undefined}

The WebTransport stream ID, or `undefined` while the stream is still pending.
Read only.

### `stream.opened`

<!-- YAML
added: REPLACEME
-->

* Type: {Promise}

A promise that fulfills once the stream has been assigned a stream ID and
opened. Read only.

### `stream.pending`

<!-- YAML
added: REPLACEME
-->

* Type: {boolean}

`true` if the stream has been created locally but has not yet been assigned a
stream ID due to stream limits. Read only.

### `stream.sendGroupId`

<!-- YAML
added: REPLACEME
-->

* Type: {bigint}

The send group identifier associated with this stream. Read only. Use
[`stream.updateSendOrderAndGroup()`][] to update it.

### `stream.sendOrder`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The send order priority associated with this stream. Read only. Use
[`stream.updateSendOrderAndGroup()`][] to update it.

### `stream.writer`

<!-- YAML
added: REPLACEME
-->

* Type: {Object}

Returns a `node:stream/iter`-compatible Writer (`writeSync`, `write`,
`writevSync`, `writev`, `endSync`, `end`, `fail`, `canWrite`, and
`Symbol.for('Stream.drainableProtocol')`) for pushing outbound data to the
stream incrementally. Non-writable streams return an already-closed Writer.

### `stream.onreset`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when the peer sends a `WT_RESET_STREAM` capsule for this
stream. Receives `(error)` with `this` bound to the stream. Read/write.

### `stream.onsessionid`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when the session ID for the stream is determined. Receives
`(sessionId)` with `this` bound to the stream. Read/write.

### `stream.onstopsending`

<!-- YAML
added: REPLACEME
-->

* Type: {Function|undefined}

Callback invoked when the peer sends a `WT_STOP_SENDING` capsule for this
stream. Receives `(error)` with `this` bound to the stream. Read/write.

### `stream[Symbol.asyncIterator]()`

<!-- YAML
added: REPLACEME
-->

* Returns: {AsyncIterableIterator} yielding {Uint8Array\[]}

Implements `Symbol.asyncIterator`, yielding batches of incoming {Uint8Array}
chunks in `for await...of` loops. Only one async iterator can be obtained per
stream; a second call throws `ERR_INVALID_STATE`. Non-readable streams return
an immediately finished iterator.

```mjs
for await (const chunks of stream) {
  for (const chunk of chunks) {
    // Process each Uint8Array chunk
  }
}
```

### `stream.destroy([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `code` {number} Optional error code.
  * `reason` {string} Optional human-readable reason.

Closes both the incoming and outgoing sides of the stream. If the stream is
already closed, this is a no-op.

### `stream.resetStream([code])`

<!-- YAML
added: REPLACEME
-->

* `code` {number|bigint} Application error code sent in the `WT_RESET_STREAM`
  capsule. **Default:** `0n`.

Aborts the outgoing side of the stream and sends a `WT_RESET_STREAM` capsule
carrying `code` and the stream's reliable size. Does nothing if the stream is
already closed.

### `stream.stopSending([code])`

<!-- YAML
added: REPLACEME
-->

* `code` {number|bigint} Application error code sent in the `WT_STOP_SENDING`
  capsule. **Default:** `0n`.

Requests that the peer stop sending data on this stream by sending a
`WT_STOP_SENDING` capsule carrying `code`. Does nothing if the stream is
already closed.

### `stream.updateSendOrderAndGroup(options)`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `sendOrder` {number} New integer send order priority.
  * `sendGroupId` {bigint} New send group identifier.

Updates the stream's scheduling priority (`sendOrder` and `sendGroupId`) in the
capsule session's priority scheduler.

[RFC 8441]: https://www.rfc-editor.org/rfc/rfc8441
[RFC 9220]: https://www.rfc-editor.org/rfc/rfc9220
[RFC 9297]: https://www.rfc-editor.org/rfc/rfc9297
[`CapsuleWebTransportSession`]: #class-capsulewebtransportsession
[`CapsuleWebTransportStream`]: #class-capsulewebtransportstream
[`Http2Stream`]: http2.md#class-http2stream
[`QuicSession`]: quic.md#class-quicsession
[`QuicStream`]: quic.md#class-quicstream
[`WebSocket`]: globals.md#websocket
[`capsules.createCapsuleWebtransportSession()`]: #capsulescreatecapsulewebtransportsessionoptions
[`draft-ietf-webtrans-http2`]: https://datatracker.ietf.org/doc/draft-ietf-webtrans-http2/
[`draft-ietf-webtrans-http3`]: https://datatracker.ietf.org/doc/draft-ietf-webtrans-http3/
[`draft-ietf-webtrans-overview`]: https://datatracker.ietf.org/doc/draft-ietf-webtrans-overview/
[`draft-richter-webtransport-websocket-06`]: https://datatracker.ietf.org/doc/draft-richter-webtransport-websocket/06/
[`net.Socket`]: net.md#class-netsocket
[`session.closed`]: #sessionclosed
[`stream.updateSendOrderAndGroup()`]: #streamupdatesendorderandgroupoptions
[`stream.writer`]: #streamwriter
