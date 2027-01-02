# DTLS

<!-- YAML
added: v26.9.0
-->

<!-- introduced_in=v26.9.0 -->

> Stability: 1.1 - Active Development

<!-- source_link=lib/dtls.js -->

The `node:dtls` module provides an implementation of the Datagram Transport
Layer Security (DTLS) protocol over UDP. DTLS provides TLS-equivalent
security guarantees for datagram-based communication, including
confidentiality, integrity, and authentication.

To use this module, it must be enabled at build time with the
`--experimental-dtls` configure flag and at runtime with the
`--experimental-dtls` CLI flag.

```bash
node --experimental-dtls app.mjs
```

```mjs
import { listen, connect } from 'node:dtls';
```

```cjs
const { listen, connect } = require('node:dtls');
```

## Permission model

When using the [Permission Model][], the `--allow-net` flag must be passed to
allow DTLS network operations. Without it, calling [`dtls.connect()`][] or
[`dtls.listen()`][] will throw an `ERR_ACCESS_DENIED` error.

```console
node --permission --allow-fs-read=* --experimental-dtls index.mjs
Error: Access to this API has been restricted. Use --allow-net to manage permissions.
  code: 'ERR_ACCESS_DENIED',
  permission: 'Net',
}
```

Creating a [`DTLSEndpoint`][] instance without connecting or listening
is permitted even without `--allow-net`, since no network I/O occurs until
[`dtls.connect()`][] or [`dtls.listen()`][] is called.

## DTLS vs TLS

DTLS is designed for UDP transport and differs from TLS in several key ways:

* No stream guarantees: Messages may arrive out of order or be lost.
  DTLS preserves datagram semantics.
* One socket, many peers: A single UDP socket can serve multiple DTLS
  sessions. The `DTLSEndpoint` manages this multiplexing.
* Cookie exchange: DTLS servers validate a new peer's address with a cookie
  (HelloVerifyRequest in DTLS 1.2, HelloRetryRequest in DTLS 1.3) before
  committing to a handshake, to prevent denial-of-service amplification
  attacks.
* Retransmission: DTLS handles handshake retransmission internally since
  UDP does not guarantee delivery.

## `dtls.listen(callback, options)`

<!-- YAML
added: v26.9.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68553
    description: Added the `ccm8IntegrityLimit` option.
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68731
    description: Added the `initialRetransmitTimeout` option.
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68731
    description: Added the `idleTimeout` option.
  - version: v27.0.0-alpha.0.3.0
    pr-url: https://github.com/nodejs/node/pull/67837
    description: Added DTLS 1.3, enabled by default, and the `minVersion`
                 and `maxVersion` options.
-->

* `callback` {Function} Called for each new DTLS session accepted by the
  server.
  * `session` {DTLSSession} The new session.
* `options` {Object}
  * `cert` {string|Buffer} Server certificate in PEM format. **Required.**
  * `key` {string|Buffer} Server private key in PEM format. **Required.**
  * `secureContext` {DTLSSecureContext} A context from
    [`dtls.createSecureContext()`][] to use instead of building one from the
    credential options below. Must have been created with `isServer: true`.
    Cannot be combined with any option the context already carries.
  * `sni` {Object|Function} Server Name Indication. A map of host names to the
    identity to serve them with, or a function returning one. Cannot be
    combined with `secureContext`; set it on the context instead. See
    [Server Name Indication][].
  * `passphrase` {string} Passphrase to decrypt `key`, if it is encrypted.
    Ignored when `key` is not encrypted. Unlike `key` and `cert`, this must be
    a string, matching [`tls.createSecureContext()`][].
  * `port` {number} Port to bind to. **Required.**
  * `host` {string} Address to bind to. **Default:** `'0.0.0.0'`.
  * `ca` {string|Buffer|string\[]|Buffer\[]} CA certificates in PEM format.
  * `ciphers` {string} OpenSSL cipher list string. Names beginning `TLS_`
    select DTLS 1.3 cipher suites; the rest select DTLS 1.2 cipher suites.
    See [Protocol versions][].
  * `minVersion` {string} The oldest protocol version to accept, `'DTLSv1.2'`
    or `'DTLSv1.3'`. **Default:** `'DTLSv1.2'`. See [Protocol versions][].
  * `maxVersion` {string} The newest protocol version to offer, `'DTLSv1.2'`
    or `'DTLSv1.3'`. **Default:** `'DTLSv1.3'`, or `'DTLSv1.2'` when DTLS 1.3
    is not supported. See [Protocol versions][].
  * `alpn` {string\[]|Buffer} ALPN protocol names. Each name must be between
    1 and 255 bytes. A `Buffer` must already be in ALPN wire format: one
    length byte followed by that many bytes, repeated.
  * `srtp` {string} Colon-separated SRTP protection profile names
    (e.g., `'SRTP_AES128_CM_SHA1_80:SRTP_AEAD_AES_128_GCM'`).
  * `requestCert` {boolean} Request a certificate from the client.
    **Default:** `false`.
  * `rejectUnauthorized` {boolean} Only has an effect together with
    `requestCert`. When `true`, a client that presents no certificate, or one
    that does not chain to a trusted CA, is rejected during the handshake and
    receives a TLS alert. When `false`, the certificate is still requested and
    verified but the handshake completes regardless, leaving the decision to
    the application via [`session.authorized`][]. **Default:** `true`.
  * `mtu` {number} Maximum size in bytes of a DTLS datagram, between `256`
    and `65535`. [`session.mtu`][] changes it for one session.
    **Default:** `1200`.
  * `handshakeTimeout` {number} Milliseconds a handshake may take before it is
    abandoned. `0` disables it. **Default:** `60000`. See
    [Handshake timeout][].
  * `ccm8IntegrityLimit` {number} How many records may fail authentication
    under one key, in a session that negotiated AES-CCM-8, before the session
    is closed. Between `128` and `11863283`. **Default:** `128`. See
    [AEAD usage limits][].
  * `initialRetransmitTimeout` {number} Milliseconds a session waits for an
    answer before it first retransmits a flight, until it has measured the
    round trip, between `50` and `60000`. Doubles with each retransmission up
    to 60 seconds. Applies to every session the endpoint accepts.
    **Default:** `1000`. See [Retransmission][].
  * `idleTimeout` {number} Milliseconds an open session may go without
    hearing from its peer before it is closed. `0` disables it. Applies to
    every session the endpoint accepts. **Default:** `0`. See
    [Idle timeout][].
  * `ipv6Only` {boolean} When `true`, an IPv6 endpoint serves IPv6 only. When
    `false`, binding `'::'` also accepts IPv4 peers, which arrive with mapped
    addresses such as `'::ffff:203.0.113.1'` -- anything keyed on the peer
    address, including `maxSessionsPerHost`, sees them in that form. Has no
    effect on an IPv4 endpoint. **Default:** `false`.
  * `reusePort` {boolean} When `true`, sets `SO_REUSEPORT`, so several
    processes may bind the same port and the kernel spreads arriving
    datagrams between them. Every one of them must set it. **Default:**
    `false`.
  * `udpReceiveBufferSize` {number} Size in bytes for the socket's receive
    buffer (`SO_RCVBUF`). Raising it gives the endpoint room for bursts that
    the default would drop. The kernel clamps this to its own maximum.
    **Default:** the system default.
  * `udpSendBufferSize` {number} Size in bytes for the socket's send buffer
    (`SO_SNDBUF`). Clamped as above. **Default:** the system default.
  * `udpTTL` {number} IP time-to-live for outgoing datagrams, from `1` to
    `255`. **Default:** the system default.
  * `maxSessions` {number} The maximum number of concurrent sessions the
    endpoint will hold. Set to `0` for no limit. **Default:** `10000`.
  * `maxSessionsPerHost` {number} The maximum number of concurrent sessions
    from any single source IP address, ignoring port. Set to `0` for no limit.
    **Default:** `1000`.
  * `sessionIdContext` {string} Opaque identifier scoping resumable sessions
    to this server, at most 32 bytes. **Default:** a value derived from
    `process.argv`, as in `tls.createServer()`.
* Returns: {DTLSEndpoint}

Creates a DTLS server bound to the specified address and port. The server
uses automatic HMAC-based cookie exchange for DoS protection. See
[Denial of service][].

Binding failures are thrown with the code the operating system gave, as in
`net` and `dgram`: an address already in use throws an error whose `code` is
`'EADDRINUSE'`, with `errno` and `syscall` set.

A remote peer can make a server session fail whenever it likes, so `callback`
should set [`session.onerror`][] on every session it is given, or observe the
session's promises. Without either, the failure is an unhandled rejection,
which by default ends the process. See [Session failures][].

```mjs
import { listen } from 'node:dtls';
import { readFileSync } from 'node:fs';

const endpoint = listen((session) => {
  session.onerror = (error) => {
    console.error('Session failed:', error.message);
  };

  session.onmessage = (data) => {
    console.log('Received:', data.toString());
    session.send('pong');
  };

  session.onhandshake = (protocol) => {
    console.log('Handshake complete:', protocol);
  };
}, {
  cert: readFileSync('server-cert.pem'),
  key: readFileSync('server-key.pem'),
  port: 4433,
});

console.log('DTLS server listening on', endpoint.address);
```

## `dtls.connect(host, port[, options])`

<!-- YAML
added: v26.9.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68553
    description: Added the `ccm8IntegrityLimit` option.
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68731
    description: Added the `initialRetransmitTimeout` option.
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68731
    description: Added the `idleTimeout` option.
  - version: v27.0.0-alpha.0.6.0
    pr-url: https://github.com/nodejs/node/pull/68344
    description: A pre-shared key may name the hash it is bound to under
                 DTLS 1.3.
  - version: v27.0.0-alpha.0.4.0
    pr-url: https://github.com/nodejs/node/pull/68039
    description: The handshake starts on the next tick, so handlers set on
                 the returned session see errors from the first flight.
  - version: v27.0.0-alpha.0.3.0
    pr-url: https://github.com/nodejs/node/pull/67837
    description: Added DTLS 1.3, enabled by default, and the `minVersion`
                 and `maxVersion` options.
-->

* `host` {string} Remote host to connect to, as an IPv4 or IPv6 literal.
  Host names are not resolved.
* `port` {number} Remote port to connect to.
* `options` {Object}
  * `ca` {string|Buffer|string\[]|Buffer\[]} CA certificates in PEM format.
  * `cert` {string|Buffer} Client certificate in PEM format.
  * `key` {string|Buffer} Client private key in PEM format.
  * `secureContext` {DTLSSecureContext} A context from
    [`dtls.createSecureContext()`][] to use instead of building one from the
    credential options below. Must **not** have been created with
    `isServer: true`. Cannot be combined with any option the context already
    carries.
  * `psk` {Object|Function} A pre-shared key as `{ identity, key[, hash] }`,
    or a function returning one. `hash` is `'sha256'` or `'sha384'`, the hash
    the key is bound to under DTLS 1.3. **Default:** `'sha256'`. See
    [Pre-shared keys][].
  * `session` {Buffer} A session from [`session.session`][] on an earlier
    connection, to resume rather than handshake in full. See
    [Session resumption][].
  * `passphrase` {string} Passphrase to decrypt `key`, if it is encrypted.
    Ignored when `key` is not encrypted. Unlike `key` and `cert`, this must be
    a string, matching [`tls.createSecureContext()`][].
  * `rejectUnauthorized` {boolean} When `true`, the server's certificate must
    both chain to a trusted CA and match the expected identity (`servername`,
    or `host` when `servername` is not set); otherwise the handshake is
    aborted and `session.opened` rejects. When `false`, the certificate is
    still verified and the handshake completes regardless, leaving the
    decision to the application via [`session.authorized`][] and
    [`session.authorizationError`][]. **Default:** `true`.
  * `servername` {string} Server name used for the SNI (Server Name
    Indication) extension and as the identity checked during certificate
    verification. **Default:** the `host` argument. Set to `''` to disable SNI.
    SNI is never sent for IP address literals.
  * `bindHost` {string} Local bind address. **Default:** `'::'` when `host` is an
    IPv6 literal, otherwise `'0.0.0.0'`. The local socket must be in the same
    address family as the peer.
  * `bindPort` {number} Local bind port. **Default:** `0` (ephemeral).
  * `alpn` {string\[]|Buffer} ALPN protocol names. Each name must be between
    1 and 255 bytes. A `Buffer` must already be in ALPN wire format: one
    length byte followed by that many bytes, repeated.
  * `srtp` {string} SRTP protection profile names.
  * `minVersion` {string} The oldest protocol version to accept, `'DTLSv1.2'`
    or `'DTLSv1.3'`. **Default:** `'DTLSv1.2'`. See [Protocol versions][].
  * `maxVersion` {string} The newest protocol version to offer, `'DTLSv1.2'`
    or `'DTLSv1.3'`. **Default:** `'DTLSv1.3'`, or `'DTLSv1.2'` when DTLS 1.3
    is not supported. See [Protocol versions][].
  * `mtu` {number} Maximum size in bytes of a DTLS datagram, between `256`
    and `65535`. [`session.mtu`][] changes it for one session.
    **Default:** `1200`.
  * `handshakeTimeout` {number} Milliseconds a handshake may take before it is
    abandoned and `session.opened` rejects. `0` disables it. **Default:**
    `60000`. See [Handshake timeout][].
  * `ccm8IntegrityLimit` {number} How many records may fail authentication
    under one key, in a session that negotiated AES-CCM-8, before the session
    is closed. Between `128` and `11863283`. **Default:** `128`. See
    [AEAD usage limits][].
  * `initialRetransmitTimeout` {number} Milliseconds the session waits for an
    answer before it first retransmits a flight, until it has measured the
    round trip, between `50` and `60000`. Doubles with each retransmission up
    to 60 seconds. **Default:** `1000`. See [Retransmission][].
  * `idleTimeout` {number} Milliseconds the open session may go without
    hearing from the server before it is closed. `0` disables it.
    **Default:** `0`. See [Idle timeout][].
* Returns: {DTLSSession}

Connects to a DTLS server. Returns a `DTLSSession` whose `opened` property
is a `Promise` that resolves when the handshake completes.

The handshake starts on the next tick, not inside `connect()`, so handlers
set on the returned session in the same tick -- [`session.onerror`][] in
particular -- are in place for anything that goes wrong while the first
flight is built or sent.

```mjs
import { connect } from 'node:dtls';
import { readFileSync } from 'node:fs';

const session = connect('127.0.0.1', 4433, {
  ca: [readFileSync('ca-cert.pem')],
});
session.onerror = (error) => {
  console.error('Session failed:', error);
};

await session.opened;
session.send('hello');

session.onmessage = (data) => {
  console.log('Received:', data.toString());
};
```

## `dtls.createSecureContext([options])`

<!-- YAML
added: v26.10.0
changes:
  - version: v27.0.0-alpha.0.6.0
    pr-url: https://github.com/nodejs/node/pull/68344
    description: A pre-shared key may name the hash it is bound to under
                 DTLS 1.3.
  - version: v27.0.0-alpha.0.3.0
    pr-url: https://github.com/nodejs/node/pull/67837
    description: Added DTLS 1.3, enabled by default, and the `minVersion`
                 and `maxVersion` options.
-->

* `options` {Object}
  * `alpn` {string\[]} ALPN protocols.
  * `ca` {string|Buffer|Array} CA certificates in PEM format. When omitted,
    the bundled default certificate authorities are used.
  * `cert` {string|Buffer} Certificate in PEM format.
  * `ciphers` {string} OpenSSL cipher list string. Names beginning `TLS_`
    select DTLS 1.3 cipher suites; the rest select DTLS 1.2 cipher suites.
    See [Protocol versions][].
  * `ecdhCurve` {string} Named curve or curve list for ECDH.
  * `isServer` {boolean} Build a context for a server. **Default:** `false`.
  * `key` {string|Buffer} Private key in PEM format.
  * `maxVersion` {string} Newest protocol version to offer. See
    [Protocol versions][].
  * `minVersion` {string} Oldest protocol version to accept. See
    [Protocol versions][].
  * `passphrase` {string} Passphrase for `key`, if it is encrypted.
  * `rejectUnauthorized` {boolean} Verification behaviour, as for
    [`dtls.listen()`][] and [`dtls.connect()`][].
  * `requestCert` {boolean} Request a certificate from the peer. Servers only.
  * `sessionIdContext` {string} Session id context. Servers only.
  * `sni` {Object|Function} Server Name Indication. Servers only. See
    [Server Name Indication][].
  * `psk` {Object|Function} Pre-shared keys. For a server, a map of
    identities to keys, each a {Buffer|TypedArray|DataView} or
    `{ key[, hash] }`, or a function returning one. For a client, as for
    [`dtls.connect()`][]. See [Pre-shared keys][].
  * `pskIdentityHint` {string} Identity hint to advertise, naming which key a
    client should pick. Requires `psk`. Servers only. DTLS 1.3 has no identity
    hint, so it is only sent in a DTLS 1.2 handshake.
  * `srtp` {string} SRTP profile list.
  * `ticketKeys` {Buffer} Session ticket keys, for resuming sessions across
    endpoints and restarts. Servers only. See [Session resumption][].
* Returns: {DTLSSecureContext}

Options marked "Servers only" require `isServer: true`. Passing one to a
client context throws `ERR_INVALID_ARG_VALUE`, rather than being ignored or
applied where it can have no effect.

Creates a reusable secure context. Pass it to [`dtls.listen()`][] or
[`dtls.connect()`][] as `secureContext` in place of the credential options.

A context holds a parsed certificate and key and, when `ca` is given, its own
certificate store; roughly 28 KiB in total. Building one per connection is
therefore expensive in memory rather than in time -- two thousand of them cost
about 54 MiB, against 2 MiB when a single context is shared. Clients opening
many connections should build the context once.

The peer identity checked during verification is **not** part of the context.
It is bound to each connection from `servername` (or the host), so one context
can be used against different peers and still reject the wrong certificate.

`isServer` is fixed when the context is created, because it selects the
underlying OpenSSL method. Passing a server context to [`dtls.connect()`][],
or a client context to [`dtls.listen()`][], throws.

```mjs
import { connect, createSecureContext, listen } from 'node:dtls';
import { readFileSync } from 'node:fs';

const serverContext = createSecureContext({
  cert: readFileSync('server-cert.pem'),
  key: readFileSync('server-key.pem'),
  isServer: true,
});

// One context, several endpoints.
const a = listen(onsession, { secureContext: serverContext, port: 5684 });
const b = listen(onsession, { secureContext: serverContext, port: 5685 });

const clientContext = createSecureContext({
  ca: readFileSync('ca-cert.pem'),
});

// One context, many connections, each verified against its own name.
const s1 = connect('192.0.2.1', 5684, {
  secureContext: clientContext,
  servername: 'a.example.com',
});
const s2 = connect('192.0.2.2', 5684, {
  secureContext: clientContext,
  servername: 'b.example.com',
});
```

## Session failures

A session fails when its handshake fails, or when it fails after the
handshake, for example on a fatal alert from its peer or on a record it
cannot accept. A failed session is destroyed, and its error is reported in
three places:

* [`session.onerror`][] is called with it.
* `session.opened` rejects with it, if the handshake had not completed.
* `session.closed` rejects with it, whether or not the handshake had
  completed. It resolves only when the session ends without an error: by
  [`session.close()`][], a `close_notify` from its peer, its endpoint
  closing, or [`session.destroy()`][] called without one.

`session.opened` also rejects, with `ERR_INVALID_STATE`, when the session is
closed or destroyed before its handshake completes. That includes a server
session whose handshake is still in progress when its endpoint is closed.
[`session.destroy()`][] called with an error, and [`endpoint.destroy()`][]
called with one, reject `session.closed` with that error, and
`session.opened` too if the handshake had not completed.

A failure is handled if either of these is true:

* `session.onerror` is set to a function. That marks both promises as
  handled, so an application that handles failures there does not also have
  to observe them.
* The promise for the phase the failure happened in is observed:
  `session.opened` for a failure during the handshake, `session.closed` for
  one after it. During the handshake `session.closed` still rejects, but is
  marked as handled, so awaiting `session.opened` alone is enough.

Otherwise the rejection is an unhandled rejection, reported as the
[`--unhandled-rejections`][] mode says, which by default ends the process.
Unlike `node:quic`, which treats every rejection of these promises as
handled, `node:dtls` does not lose a failure that nothing handles.

A session that the application closes before its handshake completes has not
failed: `session.opened` rejects with `ERR_INVALID_STATE`, but is marked as
handled. That covers [`session.close()`][] and [`endpoint.close()`][], and
[`session.destroy()`][] and [`endpoint.destroy()`][] called without an error.

A remote peer can make a server session fail at will: by sending an alert, a
certificate the server rejects, a pre-shared key identity it does not know,
or by abandoning the handshake. A server should therefore set `onerror` on
every session in its [`dtls.listen()`][] callback, before returning from it,
or observe `session.opened` and, once that resolves, `session.closed`.
Otherwise a single misbehaving client can end the process.

The same applies to an endpoint: `endpoint.closed` rejects with the error
passed to [`endpoint.destroy()`][], and setting [`endpoint.onerror`][] to a
function marks it as handled.

```mjs
import { connect, listen } from 'node:dtls';
import { readFileSync } from 'node:fs';

const endpoint = listen((session) => {
  // Marks session.opened and session.closed as handled.
  session.onerror = (error) => {
    console.error('Session from', session.remoteAddress, 'failed:', error);
  };
}, {
  cert: readFileSync('server-cert.pem'),
  key: readFileSync('server-key.pem'),
  port: 4433,
});

const session = connect('127.0.0.1', 4433, {
  ca: [readFileSync('ca-cert.pem')],
});
try {
  await session.opened;
  // ...
  await session.close();
} catch (error) {
  // A failed handshake rejects opened, and this handles it. Once opened has
  // resolved, a failure rejects closed instead, and close() returns closed.
  console.error('Connection failed:', error);
}
```

## Protocol versions

DTLS 1.2 ([RFC 6347][]) and DTLS 1.3 ([RFC 9147][]) are supported. DTLS 1.0 is
not: it is deprecated by [RFC 8996][] and has no AEAD cipher suites. Each side
offers the range from `minVersion` to `maxVersion`, and the newest version both
allow is negotiated; with none in common the handshake fails with a
`protocol_version` alert. Both versions are enabled by default.

DTLS 1.3 requires OpenSSL 4.1.1 or later, which corrects defects in earlier
releases' DTLS 1.3 support that `node:dtls` depends on. The OpenSSL bundled
with Node.js meets this. A Node.js built against an older shared OpenSSL
offers only DTLS 1.2 by default, and `minVersion` or `maxVersion` set to
`'DTLSv1.3'` throws [`ERR_INVALID_ARG_VALUE`][]. `process.versions.openssl`
names the OpenSSL in use.

```mjs
import { connect, listen } from 'node:dtls';

const endpoint = listen(onsession, { cert, key, port: 5684 });

const session = connect('192.0.2.1', 5684, { ca });
session.onerror = console.error;
const { protocol } = await session.opened;   // 'DTLSv1.3'

// A peer that only speaks DTLS 1.2 is still served; to offer only that:
const legacy = connect('192.0.2.2', 5684, { ca, maxVersion: 'DTLSv1.2' });
legacy.onerror = console.error;
```

What changes under DTLS 1.3:

* A server validates the peer's address with a cookie in a
  HelloRetryRequest rather than a HelloVerifyRequest; see
  [Denial of service][].
* The server chooses the cipher suite from the first ClientHello, before the
  peer's address is validated, because the HelloRetryRequest commits to it.
  A client the server refuses at that point, for want of a common cipher
  suite or because it offered a pre-shared key identity the server does not
  know, is sent an alert, but no session is created for it. An exception
  thrown by the `psk` callback of a server without a certificate at that
  point is reported on [`endpoint.onerror`][]; see [Pre-shared keys][].
* The server issues resumption tickets after the handshake rather than during
  it, so [`session.session`][] is `undefined` when `session.opened` settles.
  Use [`session.onsessionticket`][]; see [Session resumption][].
* A missing client certificate is refused with a `certificate_required`
  alert rather than `handshake_failure`. The server sends it after the client
  has finished its side of the handshake, but a DTLS 1.3 client waits for the
  server to acknowledge that flight, so its `session.opened` still rejects.
* A wrong pre-shared key is rejected at once with a `decrypt_error` alert,
  rather than stalling; see [Pre-shared keys][]. There is no identity hint,
  and a client's `psk` callback is called when the first ClientHello is
  built, on the tick after `dtls.connect()` returns. An `onerror` handler
  set on the returned session in the same tick therefore hears of an error
  it throws, as `session.opened` does.
* [`session.send()`][] accepts at most 16383 bytes, and
  [`session.exportKeyingMaterial()`][] at most 255 hash lengths. The first
  limit is a byte lower than the protocol allows; see [Known issues][].
* A session can replace its traffic keys with [`session.updateKey()`][]; see
  [Key updates][]. DTLS 1.2 has no KeyUpdate message, and renegotiation is
  not supported, so a DTLS 1.2 session keeps the keys its handshake made,
  and fails once it reaches a limit on their use; see
  [AEAD usage limits][].
* DTLS 1.3 has its own cipher suites, named like TLS 1.3's. As in `node:tls`,
  the names in `ciphers` that begin `TLS_` configure them and the rest
  configure DTLS 1.2. A string without any `TLS_` names leaves the default
  DTLS 1.3 suites in place, so it does not restrict a DTLS 1.3 handshake. One
  with only `TLS_` names raises `minVersion` to `'DTLSv1.3'`, since DTLS 1.2
  would have nothing to negotiate, and throws if DTLS 1.3 is not enabled.

## Server Name Indication

An endpoint can serve more than one identity by giving `listen()` an `sni`
map, or a function. Each key of a map is a host name and each value is either
a
[`DTLSSecureContext`][] created with `isServer: true`, or a plain object of
the same options [`dtls.createSecureContext()`][] takes:

```mjs
import { createSecureContext, listen } from 'node:dtls';
import { readFileSync } from 'node:fs';

const endpoint = listen(onsession, {
  cert: readFileSync('default-cert.pem'),
  key: readFileSync('default-key.pem'),
  port: 5684,
  sni: {
    'api.example.com': {
      cert: readFileSync('api-cert.pem'),
      key: readFileSync('api-key.pem'),
    },
    'www.example.com': createSecureContext({
      cert: readFileSync('www-cert.pem'),
      key: readFileSync('www-key.pem'),
      isServer: true,
    }),
    '*': {
      cert: readFileSync('default-cert.pem'),
      key: readFileSync('default-key.pem'),
    },
  },
});
```

The `'*'` key is the fallback, used when the client's name matches nothing and
when the client sends no name at all. **Without it, an unmatched name is
refused with an `unrecognized_name` alert** rather than falling back to the
endpoint's own `cert` and `key`; providing an `sni` map is taken to mean that
only the names in it are served. [`tls.createServer()`][] differs here: its
`SNICallback` falls back to the default identity silently.

Verification follows the selected identity, so an entry carrying its own `ca`
accepts only client certificates issued under it. `requestCert` and
`rejectUnauthorized` are not per-identity: they belong to the endpoint and
apply to every name it serves.

A function may be given instead of a map, for identities that are chosen
rather than enumerated:

```mjs
listen(onsession, {
  port: 5684,
  cert,
  key,
  sni: (servername) => contexts.get(servername),
});
```

It is called with the name the client asked for, or `undefined` if the client
sent no SNI extension, and returns what a map entry holds: a
[`dtls.createSecureContext()`][] result or the options to build one. Returning
nothing declines the name, which is refused exactly as an unmatched map with no
`'*'` entry is, rather than falling back to the endpoint's own certificate.

The function runs during the handshake and must return synchronously, so it
cannot consult a database. Returning a prepared context is worth doing:
building one from options parses the certificate again on every handshake.

An exception thrown by the function fails that handshake and is reported to the
session's error handler, like any other handshake failure. It does not reach
the process as an uncaught exception.

The certificate and the cipher list both follow the selected context.
Pre-shared keys do not. OpenSSL installs the PSK callbacks on the connection
when it is created, before any name is known, and selecting an identity does
not replace them, so the keys a server accepts are always the endpoint's own.
A `psk` given on an SNI identity is never consulted, and an identity cannot be
served over PSK alone.

`sni` belongs to the secure context rather than to the endpoint, so it can be
given to [`dtls.createSecureContext()`][] and cannot be combined with a
`secureContext` that already exists. Applying it to a prepared context would
reconfigure that context for every endpoint sharing it, and the identities a
server serves are part of what its context is.

A connection refused for an unrecognized name still reaches the `listen()`
callback: the session exists once the client's address is validated, which
happens before the name is examined. It then fails like any other handshake
failure.

## Denial of service

A server does not commit to a handshake, or announce a session, until the peer
has returned a cookie from the address it claims to be sending from. With only
DTLS 1.2 enabled this is stateless: nothing is kept for a peer until its
cookie comes back. With DTLS 1.3 enabled the server keeps a small pending
handshake for each new peer while the exchange completes, because a DTLS 1.3
ClientHello often spans several datagrams and the second ClientHello cannot be
verified without it. Pending handshakes are not visible to JavaScript and do
not count against `maxSessions`; at most 1024 are kept, the oldest giving way
to a new one, and each expires after 10 seconds. Nothing is sent to a peer
that has not completed the exchange except replies to datagrams it sent, each
smaller than what it answers.

Cookie exchange proves a peer can receive at its claimed address, but it does
not limit how many sessions that peer may then establish, and each session
holds a TLS state machine, two buffers and a timer. `maxSessions` bounds the
total; `maxSessionsPerHost` is what prevents one peer from taking all of it.
A peer refused by either cap is answered with silence rather than an alert,
because replying to an address that has not completed cookie exchange would
create an amplification vector; a legitimate client retransmits and is
admitted once there is room. Refusals are counted by
[`endpointStats.serverRefusedCount`][].

Deployments serving many clients behind a single NAT may need to raise
`maxSessionsPerHost`.

A session also holds its place once its handshake is done, until it is
closed, and a UDP peer can go away without saying so: a client that
crashes, loses its network, or moves to a new address keeps its session on
the server indefinitely. `idleTimeout` closes those; see [Idle timeout][].

## Handshake timeout

A handshake that never finishes is abandoned after `handshakeTimeout`
milliseconds, and its session error is `DTLS handshake timeout`.

OpenSSL already gives up on its own, but only after twelve retransmits on a
doubling backoff capped at 60 seconds -- around eight minutes in total. Until
then the session holds its place against `maxSessions` (see
[Denial of service][]),
so handshakes that are started and abandoned can occupy an endpoint for the
cost of starting them. That needs no spoofing: the peer completes the cookie
exchange and then simply stops.

The two limits coexist and whichever comes first ends the handshake. The
retransmit schedule itself is untouched, deliberately -- compressing it to
force earlier failure would cause spurious retransmissions on exactly the
lossy links DTLS is meant for. To change the schedule because the link's
round trip time is known, use `initialRetransmitTimeout`; see
[Retransmission][].

The timeout covers resumed and PSK handshakes as well, and stops applying once
the handshake completes. For a session that goes quiet after that, see
[Idle timeout][].

A handshake can stall without either peer being at fault or aware.
DTLS discards records it cannot authenticate rather than answering them
(RFC 6347 section 4.1.2.1), so under DTLS 1.2 a mismatched pre-shared key or a
cipher list with nothing in common produces silence rather than an alert. This
timeout is what ends those.

## Retransmission

DTLS runs over UDP, so a lost handshake message is recovered by sending it
again. Each flight of handshake messages starts a timer when it is sent, and
if the peer's answer has not arrived when it fires the flight is sent again
and the timer doubled. By default the timer starts at one second and backs
off to at most 60 seconds, the values [RFC 6347][] section 4.2.4.1 and
[RFC 9147][] section 5.8.2 recommend. After twelve retransmissions of one
flight the handshake fails, unless [`handshakeTimeout`][] has ended it first.
Each retransmission is counted in [`sessionStats.retransmitCount`][].

`initialRetransmitTimeout` replaces the one second starting value, which a
session uses until it has measured the round trip (see below). The doubling
and the 60 second cap stay, as both RFCs require. RFC 9147 lets a
deployment that knows its round trip time use a different value -- 1.5 times
that round trip time when it is known, and 400 milliseconds for DTLS-SRTP --
and lets constrained networks, such as multi-hop IoT meshes, use a longer one.

```mjs
import { connect } from 'node:dtls';

// A WebRTC-style peer on a path known to be fast.
const session = connect('192.0.2.1', 5004, {
  ca,
  srtp: 'SRTP_AEAD_AES_128_GCM',
  initialRetransmitTimeout: 400,
});
```

A flight is complete when the peer's answer arrives or, under DTLS 1.3, an
acknowledgement covering every message in it. Each flight after the first
then starts its timer from what the last one showed, as [RFC 9147][] section
5.8.2 recommends:

* After a flight that was not retransmitted, at 1.5 times the round trip
  measured for it, from sending the flight to its completion, and at least
  50 milliseconds. A client measures the round trip on its first flight, so
  everything after that adapts to the path.
* After a flight that was retransmitted, at the timeout it had backed off
  to, until a flight completes without being retransmitted.

The round trip includes the time the peer took to answer, so on a path
where the peer is slow to answer it errs long, which only makes a
retransmission later than it need be. A flight that is merely answered
late, after the timer has fired, is retransmitted once more than necessary;
the peer discards the copy.

Under DTLS 1.3 the peer acknowledges handshake records as they arrive, and a
retransmission resends only the messages it has not acknowledged; a partial
acknowledgement does not reset the timer. The same timer, and the same
starting value, applies to the messages sent after the handshake: a
[KeyUpdate][Key updates] and a resumption ticket are retransmitted until
acknowledged. Under DTLS 1.2 the whole flight is resent, and a session runs
no retransmission timer once its handshake is complete.

A starting value shorter than the round trip time retransmits every flight
at least once, and too short a value across many sessions adds load at the
moment a link is congested, which is why it cannot go below 50 milliseconds.
It is honoured to within about 15 milliseconds. A server's value applies to
the sessions it accepts once their peers' addresses are validated. Before
that, nothing is retransmitted to a peer: a server only answers the datagrams
the peer sends (see [Denial of service][]).

## Idle timeout

An open session that has heard nothing from its peer for `idleTimeout`
milliseconds is closed. The session sends a close\_notify in case the peer
is still there, as [`session.close()`][] does, and [`session.closed`][]
resolves: a peer going quiet is not a failure, and `onerror` is not called.
A server session's place against `maxSessions` is freed with it. The timeout
is off by default.

What resets the timer is a record from the peer that authenticates: one that
decrypts under the session's keys and is not a replay. Application data
counts, and so do the alerts, acknowledgements, key updates and resumption
tickets the peer sends after the handshake. Nothing else does:

* What this side sends does not. A server writing to a client that has gone
  away still closes the session, and a client that only ever sends closes
  its own session unless the server answers. node:dtls has no keepalive of
  its own; an application that needs a quiet session to stay open sends
  something itself, more often than the peer's `idleTimeout`.
* A datagram that fails to decrypt, or repeats a record already received,
  does not. These come from anyone who can send to the endpoint's port and
  claim the peer's address, so counting them would let an off-path sender
  keep a session open.

The timer starts when the handshake completes; until then
[`handshakeTimeout`][] applies instead. It costs nothing per session beyond
the retransmission timer each session already has, and the peer's records do
not restart it: it wakes at the deadline as it stood when it was set, and if
the peer has been heard from since, waits out the remainder.

```mjs
import { listen } from 'node:dtls';

// Sensors report every 30 seconds; give up on one after missing three.
const endpoint = listen((session) => {
  session.onmessage = (data) => record(session.remoteAddress, data);
}, { cert, key, port: 5684, idleTimeout: 100_000 });
```

## Pre-shared keys

DTLS can authenticate with a key both peers already hold instead of a
certificate (RFC 4279). This is how it is usually deployed to constrained
devices, which frequently have no certificate at all.

A server gives the identities it accepts; a client gives the one it is. No
certificate is needed on either side:

```mjs
import { connect, listen } from 'node:dtls';

const endpoint = listen(onsession, {
  port: 5684,
  psk: { 'device-42': deviceKey },
});

const client = connect('192.0.2.1', 5684, {
  psk: { identity: 'device-42', key: deviceKey },
});
```

Either side may pass a function instead, for keys that are looked up or
derived rather than known up front. A server's is called with the identity the
client offered and returns the key, or nothing to refuse it. A client's is
called with the server's identity hint, if it sent one, and returns
`{ identity, key }`, with a `hash` if it has one (see [PSK hash][]). A DTLS 1.3
client offers its key in its first message, before the server has said
anything, so there the callback is called without a hint, once for each
ClientHello it sends:

```mjs
listen(onsession, {
  port: 5684,
  psk: (identity) => deriveKey(masterSecret, identity),
});
```

The callback runs during the handshake and must return synchronously, so it
cannot consult a database. Where both are given, the map is checked first and
the callback is only reached when the map has no answer -- a configuration
using only the map never runs JavaScript inside the handshake.

Under DTLS 1.3 a server's callback is called once per handshake, and when
depends on whether the server has a certificate. A DTLS 1.3 client offers its
key in its first ClientHello, which the server answers with the cookie that
validates the client's address (see [Denial of service][]). Anyone who can
reach the port can send that ClientHello, from any address they claim.

* A server with a certificate does not call the callback for it. It answers
  with the cookie without the key, and calls the callback for the ClientHello
  that returns the cookie, from a client known to receive at its address.
  The one exception is a client that sends no signature algorithm the
  certificate can be used with, as a client that only wants the pre-shared
  key need not: the server cannot answer that client without the key, and
  calls the callback for its first ClientHello as a server without a
  certificate does.
* A server without a certificate cannot answer the first ClientHello without
  the key, so it calls the callback for it, before the client's address is
  validated, and keeps the answer for the second. Of the identities a
  ClientHello offers, it asks about the first alone, not counting the ticket
  of a session the client also offers to resume: a client that has not
  validated its address can make the server run the callback once per
  datagram it sends, and no more. Keep such a callback cheap, or use the map.

An exception thrown by the callback fails that handshake and is reported to
the session's error handler. It does not reach the process as an uncaught
exception. A server's callback that returns an object without a usable `key`
or `hash` is reported the same way, as a `TypeError`; anything else that is not
a key, such as `undefined`, refuses the identity.

### PSK hash

Under DTLS 1.3 a pre-shared key is bound to one hash, and can only be used with
cipher suites using it (RFC 8446 section 4.2.11). A key that does not say is
bound to SHA-256, which is what RFC 8446 specifies for an external key without
one. A key bound to SHA-384 says so, and both sides must agree:

```mjs
listen(onsession, {
  port: 5684,
  psk: { 'device-42': { key: deviceKey, hash: 'sha384' } },
});

connect('192.0.2.1', 5684, {
  psk: { identity: 'device-42', key: deviceKey, hash: 'sha384' },
});
```

In a server's map a key is given either as itself or as `{ key, hash }`, and a
server's callback may return either. A client gives `hash` beside `identity`
and `key`, in the option or in what its callback returns. `hash` is
`'sha256'` or `'sha384'`, the two hashes DTLS 1.3 cipher suites use.

A server looks the client's identity up before it chooses a cipher suite, and
when it finds a key it chooses among the suites of that key's hash the client
offered. A server with a certificate and a callback does not know the key yet
when it chooses (see [Pre-shared keys][]), and chooses by the hash of the
proof of the key the client sent with it, which is the hash the client's key
is bound to. This holds when the server also has a certificate, which would
otherwise take the client's first suite. A client that offers no suite of the
key's hash is not refused at that point, but the key is not used; a server
with a certificate may still complete the handshake with it.

A key the two sides bind to different hashes cannot be used. If the client
offered a suite of the server's hash, which a client with a callback does, the
server checks the client's proof of the key against that hash and fails the
handshake with a `decode_error` alert, even if it has a certificate. If the
client offered none, or the server's key came from a callback on a server
with a certificate, the key is ignored as described above.

DTLS 1.2 binds a key to no hash: its PSK cipher suites each carry their own.
The hash is accepted and ignored there, so one configuration serves both
versions.

### Cipher suites

The default DTLS 1.2 cipher list excludes PSK, so giving `psk` without `ciphers`
enables the PSK suites. DTLS 1.3 needs no special suites for PSK, but a key can
only be used with suites of its hash (see [PSK hash][]), so a client given
`psk` without `ciphers` offers only those: `TLS_AES_128_GCM_SHA256` and
`TLS_CHACHA20_POLY1305_SHA256` for a SHA-256 key, `TLS_AES_256_GCM_SHA384` for
a SHA-384 key. A client with a `psk` callback does not know the hash until the
callback has run, which is after its suites have been sent, so it offers all
three, the SHA-256 suites first. Supplying `ciphers` disables all of this and
uses exactly what was asked for.

A server chooses a suite of the hash of the client's key whatever order the
client lists its suites in, so a client from another implementation that
prefers a SHA-384 suite is still served with a SHA-256 key. A server from
another implementation may not: one holding a certificate can take the
client's first suite and commit to it in the HelloRetryRequest. A client does
not offer a key of another hash in its second ClientHello, and the server may
then go on with its certificate. Against such a server a client with a
callback can use SHA-256 keys, which match its first suites, but needs
`ciphers` for a SHA-384 key.

A server keeps the certificate suites as well, since it may serve both kinds
of client on one port. A client does not: a client that configured a
pre-shared key and no CA wants the key, and leaving the certificate suites
enabled would let a server choose one, failing the handshake while verifying a
certificate the caller never meant to rely on.

Forward-secret PSK key exchanges are preferred over plain PSK of the same
strength. Plain PSK derives its keys from the shared secret alone, so anyone
who later learns that key can decrypt traffic they recorded earlier. `RSA-PSK`
is excluded: it needs a certificate and adds no forward secrecy.

CoAP requires `TLS_PSK_WITH_AES_128_CCM_8` (RFC 7252), whose 64-bit
authentication tag OpenSSL rejects at security level 1 and above. Node.js
default is above it, so that suite has to be asked for explicitly and with the
security level lowered:

```mjs
listen(onsession, { port: 5684, psk, ciphers: 'PSK-AES128-CCM8@SECLEVEL=0' });
```

The short tag also lets a session using it be ended by 128 forged records;
see `ccm8IntegrityLimit` under [AEAD usage limits][].

### Failure modes

Under DTLS 1.3 a wrong key fails the handshake straight away with a
`decrypt_error` alert, because the client proves it holds the key in its
ClientHello. What follows describes DTLS 1.2.

A wrong key does not produce an error. The identity only names the key, so the
handshake proceeds and the two sides derive different secrets; the first
record that fails authentication is then discarded rather than answered, since
DTLS discards invalid records instead of replying to them (RFC 6347 section
4.1.2.1). Neither peer is told anything and both retransmit.

A cipher list with nothing in common behaves the same way, which is what makes
the `CCM8` case above present as a stall rather than a rejection. Both are
ended by [`handshakeTimeout`][], after 60 seconds by default.

An identity the server does not recognise is refused outright, and the client
sees the handshake fail.

## Session resumption

A resumed handshake skips the server's certificate, which matters more here
than it does over TCP: the `Certificate` flight is fragmented across several
datagrams, and losing any one of them costs a retransmission timeout. Measured
on loopback, a full handshake has the server send 1850 bytes in 4 packets
against 280 bytes in 3 for a resumed one.

A client reads [`session.session`][] once the session is open and passes it to
a later [`dtls.connect()`][]:

```mjs
import { connect } from 'node:dtls';

const first = connect('192.0.2.1', 5684, { ca, servername: 'device.example' });
first.onerror = console.error;
await first.opened;
const ticket = first.session;        // Buffer.
await first.close();

const second = connect('192.0.2.1', 5684, {
  ca,
  servername: 'device.example',
  session: ticket,
});
second.onerror = console.error;
await second.opened;
console.log(second.reused);          // True.
```

Under DTLS 1.3 the server sends its tickets once the handshake has completed,
so there is nothing to resume with when `opened` settles. Set
[`session.onsessionticket`][], which is called with each ticket as it arrives
under either version:

```mjs
const first = connect('192.0.2.1', 5684, {
  ca, servername: 'device.example', maxVersion: 'DTLSv1.3',
});
first.onerror = console.error;
first.onsessionticket = (ticket) => saveForLater(ticket);
await first.opened;
```

A session that the server will not accept -- expired, or issued by a different
endpoint -- is not an error. The handshake simply proceeds in full, and
[`session.reused`][] is `false`.

The cookie exchange still happens for a resumed handshake, so resumption is not
a way around the address validation described under [Denial of service][].

### Binding to the authenticated host

A session may only be resumed against the identity it was authenticated for --
the `servername`, or the host when there is none. Reusing it for anything else
throws.

This is not a convenience check. A resumed handshake does not re-send or
re-verify the peer's certificate; it inherits the authenticated identity of the
original session. Replaying a session against a different host would therefore
skip verification while appearing to succeed. For the same reason a `session`
that did not come from [`session.session`][] is rejected outright: nothing
records which identity it belongs to, so it cannot be checked.

### Resuming under `rejectUnauthorized`

A session carries the verification result it was established with, so a session
established with `rejectUnauthorized: false` cannot be resumed by a connection
that asked for a verified peer. The handshake fails:

```mjs
import { connect } from 'node:dtls';

// Connected without verifying anything.
const first = connect('192.0.2.1', 5684, { rejectUnauthorized: false });
first.onerror = console.error;
await first.opened;
console.log(first.authorized);         // False.
const ticket = first.session;
await first.close();

const second = connect('192.0.2.1', 5684, {
  rejectUnauthorized: true,
  session: ticket,
});
second.onerror = console.error;
await second.opened;                   // Rejects: verification failed.
```

The host is the same in both, so binding the session to its authenticated
identity does not cover this on its own; what differs is whether the caller
asked for the peer to be verified. Because a resumed handshake runs no
verification of its own, the recorded result is re-checked once it completes,
and a session whose peer never verified is refused wherever verification is
required. [`session.authorized`][] and [`session.authorizationError`][] report
the recorded result on a resumed session either way.

### Ticket keys

The key that encrypts session tickets is generated at random for each context,
so by default a ticket is only good for the endpoint that issued it and only
until the process restarts. Give every endpoint the same `ticketKeys` to let
tickets be resumed across a restart or a cluster:

```mjs
import { listen } from 'node:dtls';
import { randomBytes } from 'node:crypto';

const ticketKeys = randomBytes(80);    // Share this between processes.
const endpoint = listen(onsession, { cert, key, port: 5684, ticketKeys });
```

The length is OpenSSL's: a key name followed by an HMAC key and an AES key. It
differs from the 48 bytes [`tls.createServer()`][] uses, which is a layout
`node:tls` defines for itself. Supplying the wrong length throws and reports
the length expected.

Ticket keys are long-lived secrets. Anyone holding them can decrypt tickets and
recover the sessions they protect, so treat them as key material and rotate
them.

## Known issues

The OpenSSL 4.1 bundled with Node.js has defects and limitations in its DTLS
support that affect `node:dtls`. Each is described here with what Node.js
does about it and what remains visible to an application.

### Records of 16384 bytes under DTLS 1.3

[RFC 8446][] section 5.4 allows a record to carry up to 16384 bytes of data,
followed by one byte holding its content type and optional padding. On
receiving a DTLS 1.3 record, OpenSSL checks its size against 16384 before
removing the content type byte and the padding, so a record carrying 16384
bytes of data counts as 16385 and the receiver ends the association with a
`record_overflow` alert.

[`session.send()`][] therefore accepts at most 16383 bytes under DTLS 1.3,
and 16384 under DTLS 1.2, which is not affected. This also keeps a Node.js
peer from ending the session of any other peer that uses OpenSSL. A peer of
another implementation can still send a full-length record, or pad a record
past 16384 bytes, and a Node.js session that receives one fails: its
[`session.onerror`][] is called with an error whose message includes
`record layer failure`, its `session.closed` rejects with the same error, and
the peer receives the `record_overflow` alert.

### Connection IDs

OpenSSL 4.1 does not support connection IDs ([RFC 9146][] for DTLS 1.2,
[RFC 9147][] section 9 for DTLS 1.3), and neither does `node:dtls`. A
Node.js client never offers them, and a Node.js server ignores the offer
from a client that does, so the session goes ahead without them.

Without connection IDs a session is bound to the address and port of its
peer: an endpoint finds the session a datagram belongs to by the address it
came from. If the peer's address changes during a session, for example when
a NAT rebinds an idle flow to a new port or a client moves to another
network, its datagrams no longer reach the session and what the session
sends goes to the old address. Neither side is told, so an application sees
only silence from the peer. A server drops the datagrams from the new
address, counting them in [`endpointStats.serverRejectedCount`][], and the
old session remains, counting against `maxSessions`, until it is closed or
destroyed.

The client has to connect again; [Session resumption][] makes that cheaper.
Traffic at intervals shorter than the NAT's binding timeout keeps the
binding, and so the address, from changing while a session is idle.

### Key updates right after the handshake

A DTLS 1.3 client can complete the handshake on receiving a session ticket,
before the server's acknowledgement of the client's last handshake message
has arrived. That acknowledgement can be lost, and the client then
retransmits the message until it gets another. An OpenSSL server that has
moved on to the client's next keys no longer reads that message, so it never
acknowledges it, and an OpenSSL client does not start using its new keys
while anything it sent before the KeyUpdate is unacknowledged. A KeyUpdate
sent too early would therefore never complete.

A Node.js session does not start a key update until everything it has sent
is acknowledged, and holds its answer to the peer's request for one in the
same way. After such a loss the update is delayed by the retransmission
timeout.

One case remains. OpenSSL can send the answer to a request on its own when
its retransmission timer expires, so a server that calls
[`session.updateKey()`][] with `requestPeer` as soon as the handshake
completes can, if several datagrams in a row are lost, still leave the client
unable to complete its answer. The client's session then fails with
`DTLS retransmission timeout`. A server that updates its keys that early
over a lossy network can avoid this with `requestPeer: false`.

### Session tickets that overtake the end of the handshake

A DTLS 1.3 server acknowledges the client's last handshake message and then
sends its session tickets. A server that uses OpenSSL sends them all at once,
by default two. If the network loses or reorders these so that the second
ticket reaches the client before both the acknowledgement and the first
ticket, an OpenSSL client sets the second ticket aside, discards it on
completing the handshake, and acknowledges it all the same. The server
therefore never sends it again, and the client waits for it before processing
any later handshake message.

A Node.js server avoids this by sending its second ticket only once the
client has acknowledged the first. A Node.js client can still encounter it
with a server of another kind.

Such a session stays usable until its keys are updated: application data is
not affected, and the first ticket still arrives, so
[`session.onsessionticket`][] is called once rather than twice. The client's
[`session.updateKey()`][] does not complete, though, unless `requestPeer` is
`false`. A server that updates its keys, or is asked to by the client,
retransmits a KeyUpdate that the client never acknowledges, and with OpenSSL
sends no more application data. That includes the automatic updates described
under [AEAD usage limits][]. An application that updates its keys can apply a
time limit of its own to `updateKey()` and connect again.

## Key updates

A DTLS 1.3 session can replace its traffic keys without a new handshake by
sending a KeyUpdate ([RFC 9147][] section 8, [RFC 8446][] section 4.6.3).
Each side derives the next generation of its sending keys from the current
traffic secret, so records sent after the update cannot be decrypted with
keys recovered for earlier ones, and the keys protecting earlier records
are not derivable from the new ones.

```mjs
await session.updateKey();                       // Both directions.
await session.updateKey({ requestPeer: false }); // This side's sending keys.
```

Either side can start an update, and updates that both sides start at the
same time complete. A session also updates the keys by itself before they
reach the AEAD usage limits; see [AEAD usage limits][].

A session that sends a KeyUpdate waits for the peer to acknowledge it before
it uses the new keys, as [RFC 9147][] section 8 requires. While it waits:

* [`session.send()`][] holds the data and sends it once the acknowledgement
  arrives, in order with anything sent before and after. At most 1 MiB is
  held; past that `send()` throws `ERR_INVALID_STATE`. A session answering an
  update its peer requested waits in the same way.
* Application data that arrives is delivered once the acknowledgement has
  been processed. OpenSSL holds up to 100 records meanwhile and discards any
  beyond that.
* [`session.close()`][] cannot send its `close_notify`, since OpenSSL refuses
  to shut down mid-exchange. The session is still closed locally, but the
  peer is not told; data still held is discarded.

A lost KeyUpdate is retransmitted on the same timer as the handshake, and
counted in [`sessionStats.retransmitCount`][]. If it is never acknowledged
the session fails with `DTLS retransmission timeout` after OpenSSL's twelve
retransmits, about eight minutes.

The secret for each new generation is reported to [`session.onkeylog`][] by
both peers, labelled `CLIENT_TRAFFIC_SECRET_N` or `SERVER_TRAFFIC_SECRET_N`
with no generation number; generations are in the order logged. The secret
that keying material is exported from does not change, so
[`session.exportKeyingMaterial()`][] returns the same as before an update.

### AEAD usage limits

The cipher protecting a session's records limits how they may be used with
one key ([RFC 9147][] section 4.5.3). Node.js counts both kinds of use for
every session that negotiated an AEAD cipher, which includes every DTLS 1.3
suite and the GCM, CCM and ChaCha20-Poly1305 suites of DTLS 1.2:

* Confidentiality: how many records may be protected with one key.
* Integrity: how many records may fail authentication under one key. TLS
  ends a connection at the first record that fails, but DTLS discards it and
  carries on, so without a limit an attacker gets as many attempts at a
  forgery as it can send.

| Cipher            | Confidentiality  | 1.3 integrity    | 1.2 integrity    |
| ----------------- | ---------------- | ---------------- | ---------------- |
| AES-GCM           | 2<sup>24.5</sup> | 2<sup>36</sup>   | 2<sup>28</sup>   |
| ChaCha20-Poly1305 | none             | 2<sup>36</sup>   | 2<sup>36</sup>   |
| AES-CCM           | 2<sup>23</sup>   | 2<sup>23.5</sup> | 2<sup>23.5</sup> |
| AES-CCM-8         | 2<sup>23</sup>   | not negotiated   | 2<sup>7</sup>    |

The last two columns are the integrity limits under DTLS 1.3 and DTLS 1.2.
The figures are those of [RFC 8446][] section 5.5 and [RFC 9147][] section
4.5.3 and appendix B, and for AES-GCM under DTLS 1.2 those of [RFC 9325][]
section 4.4. They concern the cipher rather than the protocol version, so
the DTLS 1.2 suites built on the same ciphers get the same limits. A DTLS
1.2 CBC suite has none. OpenSSL does not offer AES-CCM-8 for DTLS 1.3, and
for DTLS 1.2 only if `ciphers` lowers the security level to 0
(`'PSK-AES128-CCM8:@SECLEVEL=0'`). Its short tag leaves it only
2<sup>7</sup> forgery attempts; [RFC 9147][] does not allow it in DTLS
without further protection against forgery, and anyone able to send 128
forged records to a session using it can end the session.

That is little for an attacker who can spoof the peer's address, and
AES-CCM-8 is the suite CoAP requires. The `ccm8IntegrityLimit` option of
[`dtls.listen()`][] and [`dtls.connect()`][] raises the limit, at most to
AES-CCM's own, trading a session that is harder to end for a forgery that is
more likely to succeed. Each attempt succeeds with a probability of about
2<sup>-64</sup>, so the chance that one of _n_ does is about
_n_ / 2<sup>64</sup>:

| `ccm8IntegrityLimit`  | Chance of a forgery | Forged records to end a session |
| --------------------- | ------------------- | ------------------------------- |
| `128` (default)       | 2<sup>-57</sup>     | 128                             |
| `65536`               | 2<sup>-48</sup>     | 65,536                          |
| `11863283` (the most) | 2<sup>-40.5</sup>   | about 12 million                |

The first is the margin the other limits are chosen for.
[`sessionStats.recordsRejected`][] shows how close a session is to the
limit.

A DTLS 1.3 client keeps both directions well inside the limits:

* Once it has protected half the confidentiality limit's records with one
  key, or received half that many under the server's key, or seen half the
  integrity limit's records fail authentication, it updates the keys in both
  directions, as [`session.updateKey()`][] with `requestPeer` does.
* Data passed to [`session.send()`][] while the update is in progress is
  held as during any other key update. A burst held for that long is sent
  only up to the point at which the next update is due, and the rest after
  it.
* [`session.updateKey()`][] called while an automatic update is in progress
  completes with that update rather than throwing.

A DTLS 1.3 server does the same, at different points:

* Once it has protected three quarters of the confidentiality limit's records
  with one key. A Node.js client has normally updated the keys by then,
  having received half that many, so that the two sides do not both start an
  update at the same point. A client of another implementation may not count
  what it receives.
* Once half the integrity limit's records have failed authentication under
  the client's key, which only the server can see.

A session that reaches a limit sends `close_notify`, so its peer sees the
session close normally, and fails with an error reported to
[`session.onerror`][]:

* [`ERR_DTLS_INTEGRITY_LIMIT`][] at the integrity limit. Under DTLS 1.3 the
  automatic updates normally keep either side from getting there; a DTLS
  1.2 session has no way to replace its keys.
* [`ERR_DTLS_CONFIDENTIALITY_LIMIT`][] at the confidentiality limit. The
  `close_notify` is the last record the limit allows, so the session sends
  one record of data fewer than the limit. This is where a DTLS 1.2 session
  ends, as it cannot update its keys: at 2<sup>24.5</sup> records for
  AES-GCM, about 24 million. An application expecting to send that much has
  to connect again before then. A DTLS 1.3 session gets there only if it
  could not start an automatic update in the millions of records left to it,
  because the peer had not acknowledged something sent earlier, such as a
  session ticket, or because all of them were sent from inside one callback.

A call to [`session.send()`][] made from inside a callback while the session
is reading, once the limit has been reached and before the session has
failed, throws the same error rather than sending.

OpenSSL discards a record that fails authentication without reporting it.
What it does report is each record it reads under keys it holds, before
checking it, and each one that it then decrypts, so Node.js counts the
difference. A record discarded as a duplicate or a replay is counted too, so
the count errs on the high side.
[`sessionStats.recordsRejected`][] gives the count for the whole session.

## Class: `DTLSSecureContext`

<!-- YAML
added: v26.10.0
-->

An opaque, reusable bundle of credentials and TLS settings, created by
[`dtls.createSecureContext()`][]. It cannot be constructed directly.

### `secureContext.isServer`

* Returns: {boolean} `true` if the context was created for a server.

## Class: `DTLSEndpoint`

<!-- YAML
added: v26.9.0
-->

Manages a UDP socket and multiplexes DTLS sessions.

### `endpoint.address`

* Returns: {Object} `{ address, family, port }`

The local address the endpoint is bound to.

### `endpoint.stats`

<!-- YAML
added: v26.9.0
-->

* Type: {DTLSEndpoint.Stats}

The statistics collected for this endpoint. Read only. The stats object is
live and updated as data flows through the endpoint.

### `endpoint.busy`

* {boolean}

When `true`, the endpoint rejects new incoming connections. Can be set
to implement backpressure.

### `endpoint.close()`

* Returns: {Promise} Resolves when the endpoint is fully closed.

Gracefully closes the endpoint. All active sessions are closed with
`close_notify` alerts before the UDP socket is released. A session whose
handshake had not completed rejects `session.opened` with
`ERR_INVALID_STATE`, which is marked as handled. See [Session failures][].

### `endpoint.destroy([error])`

* `error` {Error}

Immediately destroys the endpoint without sending `close_notify` alerts. Its
sessions are destroyed too. When `error` is given, `endpoint.closed` rejects
with it, as do the `closed` promise of each of those sessions and the
`opened` promise of any whose handshake had not completed. For a session,
only `opened` is reported as an unhandled rejection if its handshake had not
completed, and `closed` if it had, unless [`session.onerror`][] is set or that
promise is observed. `endpoint.closed` is reported unless
[`endpoint.onerror`][] is set or it is observed. See [Session failures][].

### `endpoint.destroyed`

* {boolean} True once the endpoint has been destroyed.

### `endpoint.closed`

<!-- YAML
added: v26.9.0
changes:
  - version: v27.0.0-alpha.0.4.0
    pr-url: https://github.com/nodejs/node/pull/68039
    description: A rejection is no longer always treated as handled; setting
                 `endpoint.onerror` marks it as handled.
-->

* {Promise} Resolves when the endpoint has fully closed, or rejects with the
  error passed to [`endpoint.destroy()`][].

Unless [`endpoint.onerror`][] is set, a rejection that nothing awaits or
catches is an unhandled rejection. See [Session failures][].

### `endpoint[Symbol.asyncDispose]()`

Equivalent to calling `endpoint.close()`.

### `endpoint.onerror`

<!-- YAML
added: v27.0.0-alpha.0.3.0
-->

* {Function}
  * `error` {Error}

Set to receive errors that belong to the endpoint rather than to any one
session. Neither closes the endpoint. They are:

* A failure reported by the UDP socket while receiving.
* An exception thrown by the `psk` callback of a server without a
  certificate for a DTLS 1.3 client whose address has not yet been
  validated. Such a server asks the callback about the client's opening
  ClientHello, before there is a session to report to (see
  [Pre-shared keys][]), so the exception is passed here, as thrown, and the
  client is refused. A peer that has not proven its address can cause this
  once for each ClientHello it sends, so the handler should be cheap.

Without a handler these errors are discarded.

Setting the handler to a function also marks [`endpoint.closed`][] as
handled, so a rejection from [`endpoint.destroy()`][] that nothing observes
is not reported as an unhandled rejection. Removing the handler later does not
undo that.

## Class: `DTLSEndpoint.Stats`

<!-- YAML
added: v26.9.0
-->

A view of the collected statistics for an endpoint.

### `endpointStats.createdAt`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} A timestamp indicating when the endpoint was created. Read only.

### `endpointStats.destroyedAt`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} A timestamp indicating when the endpoint was destroyed. Read only.

### `endpointStats.bytesReceived`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of bytes received by this endpoint. Read only.

### `endpointStats.bytesSent`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of bytes sent by this endpoint. Read only.

### `endpointStats.packetsReceived`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of UDP packets received by this endpoint. Read only.

### `endpointStats.packetsSent`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of UDP packets sent by this endpoint. Read only.

### `endpointStats.serverSessions`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of peer-initiated sessions accepted by this
  endpoint. Read only.

### `endpointStats.clientSessions`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of sessions initiated by this endpoint. Read only.

### `endpointStats.serverBusyCount`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of incoming connections rejected because the
  endpoint was marked busy. Read only.

### `endpointStats.serverRejectedCount`

<!-- YAML
added: v26.10.0
-->

* Type: {bigint} The number of datagrams discarded before a handshake was
  attempted because they could not be a ClientHello. Read only.

Datagrams arriving at a listening endpoint that do not match an existing
session are screened for the shape of a DTLS ClientHello record before any
state is allocated for them. A steadily rising value indicates junk or scan
traffic rather than failing clients, which are counted as sessions that never
complete.

### `endpointStats.serverRefusedCount`

<!-- YAML
added: v26.10.0
-->

* Type: {bigint} The number of otherwise valid handshake attempts refused
  because the endpoint was at `maxSessions` or the peer was at
  `maxSessionsPerHost`. Read only.

### `endpointStats.isConnected`

<!-- YAML
added: v26.9.0
-->

* Type: {boolean}

`true` if the stats object is still connected to the underlying endpoint.
Once the endpoint is destroyed, the stats become a stale snapshot.

## Class: `DTLSSession`

<!-- YAML
added: v26.9.0
-->

Represents a DTLS association with a single remote peer.

### `session.send(data)`

* `data` {string|Buffer|TypedArray|DataView} The data to send. At most 16384
  bytes, or 16383 under DTLS 1.3. A view sends the bytes it covers, so an
  offset or a subarray is sent as given rather than as the whole buffer behind
  it.
* Returns: {number} The number of bytes written to the DTLS layer.

Send application data to the peer. The data is encrypted by DTLS before
being sent over UDP. Can only be called after the handshake completes
(`session.opened` has resolved).

DTLS carries application data in a single record per datagram and does not
fragment it, so `data` must fit in one record. Sending more throws
`ERR_OUT_OF_RANGE`. This limit is independent of the `mtu` option: a record
larger than the path MTU is still sent, and is fragmented by IP. The DTLS 1.3
limit is a byte lower than the protocol allows, because a receiver using
OpenSSL, Node.js included, would end the association on a record carrying
16384 bytes; see [Known issues][].

Throws `ERR_INVALID_STATE` if the handshake has not completed, or if the
session is closed or destroyed.

A successful return means the data was handed to the DTLS layer and written
to the socket, not that the peer received it. DTLS runs over UDP, so
application data may still be lost in transit. While a DTLS 1.3 key update is
waiting to be acknowledged the data is held and written afterwards instead;
see [Key updates][].

### `session.close()`

* Returns: {Promise} `session.closed`.

Initiates a graceful DTLS shutdown by sending a `close_notify` alert. On a
session that has already failed or been destroyed this does nothing, and the
promise returned is `session.closed` as that left it: rejected, if the
session failed.

### `session.destroy([error])`

Immediately destroys the session without sending `close_notify`.

### `session.destroyed`

* {boolean} True once the session has been destroyed, whether by
  [`session.destroy()`][], by a close, or by its endpoint going away.

### `session.endpoint`

* {DTLSEndpoint} The endpoint carrying this session. For a session from
  [`dtls.listen()`][] this is the listening endpoint, shared with every other
  session on it; for one from [`dtls.connect()`][] it is the endpoint created
  to carry that session alone.

### `session.servername`

* {string|undefined} The server name for this session: the name the client
  sent in the SNI extension, read on either side of the connection.
  `undefined` when no name was sent. See [Server name indication][].

### `session.opened`

<!-- YAML
added: v26.9.0
changes:
  - version: v27.0.0-alpha.0.4.0
    pr-url: https://github.com/nodejs/node/pull/68039
    description: A rejection is no longer always treated as handled; setting
                 `session.onerror` marks it as handled.
-->

* {Promise} Resolves with `{ protocol }` when the DTLS handshake completes.

Rejects if the handshake fails, and also if the session is closed or
destroyed before the handshake completes -- in that case with
`ERR_INVALID_STATE`, or with the error passed to
[`session.destroy()`][] if one was given. The promise always settles, so
awaiting it cannot hang.

Unless [`session.onerror`][] is set, a rejection that nothing awaits or
catches is an unhandled rejection, except when the application closed the
session or its endpoint, or destroyed either without an error. See
[Session failures][].

### `session.closed`

<!-- YAML
added: v26.9.0
changes:
  - version: v27.0.0-alpha.0.4.0
    pr-url: https://github.com/nodejs/node/pull/68039
    description: Rejects with the session's error when the session fails,
                 where it used to resolve. A rejection is no longer always
                 treated as handled; setting `session.onerror` marks it as
                 handled.
-->

* {Promise} Settles when the session is fully closed. Resolves when the
  session ends without an error: by [`session.close()`][], a `close_notify`
  from the peer, its endpoint closing, or [`session.destroy()`][] called
  without one. Rejects with the session's error when the session fails,
  during the handshake or after it, and with the error passed to
  [`session.destroy()`][] or [`endpoint.destroy()`][] when it is destroyed
  with one. The promise always settles, so awaiting it cannot hang.

A rejection for a failure during the handshake is marked as handled, since
[`session.opened`][] rejects with the same error and is the one reported. For
a failure after the handshake, unless [`session.onerror`][] is set, a
rejection that nothing awaits or catches is an unhandled rejection. See
[Session failures][].

### `session.remoteAddress`

* Returns: {Object} `{ address, family, port }`

### `session.protocol`

* Returns: {string} The negotiated DTLS protocol version
  (e.g., `'DTLSv1.2'`).

### `session.cipher`

* Returns: {Object} `{ name, standardName, version }`

### `session.peerCertificate`

* Returns: {string|undefined} The peer's certificate in PEM format, or
  `undefined` if the peer sent none.

This is the leaf certificate as PEM text and nothing else. For the issuer chain
and the parsed fields, use [`session.peerX509Certificate`][], whose `toString()`
returns this same PEM. Use [`session.authorized`][] and
[`session.authorizationError`][] for the verification result rather than
parsing either.

### `session.peerX509Certificate`

<!-- YAML
added: v26.10.0
-->

* Returns: {X509Certificate|undefined} The peer's certificate, or `undefined`
  if the peer sent none.

An [`X509Certificate`][] for the peer's leaf certificate. The issuer chain is
reachable through its `issuerCertificate` property, and the parsed fields --
`subject`, `issuer`, `validFrom`, `validTo`, `fingerprint256`, `serialNumber`
and the rest -- are properties of that object.

Where [`tls.TLSSocket.getPeerCertificate()`][] returns a plain dictionary with
`valid_from`, `valid_to` and a chain walked through `issuerCertificate`, this
returns the same `X509Certificate` class that
[`tls.TLSSocket.getPeerX509Certificate()`][] does. Call `toLegacyObject()` on
it to get the dictionary form.

The same object is returned on every access once the peer's certificate is
available.

### `session.session`

<!-- YAML
added: v26.10.0
-->

* Returns: {Buffer|undefined} An opaque session for resuming this connection
  later, or `undefined` on a server session, before the handshake completes,
  or under DTLS 1.3 before the server's first ticket has arrived.

Pass it as the `session` option to a later [`dtls.connect()`][]. It is bound to
the host this connection authenticated against and is refused elsewhere; see
[Session resumption][].

Server sessions return `undefined`: a server has no identity to bind the value
to, and it is the client that carries a session between connections.

### `session.reused`

<!-- YAML
added: v26.10.0
-->

* Returns: {boolean} `true` if this connection resumed an earlier session
  rather than performing a full handshake.

Like [`session.authorized`][], this reads `false` once the session is closed.

### `session.authorized`

<!-- YAML
added: v26.10.0
-->

* Returns: {boolean} `true` if the peer presented a certificate chain that
  verified against the configured certificate authorities, and, for a client,
  matched the requested identity. `false` before the handshake completes.

### `session.authorizationError`

<!-- YAML
added: v26.10.0
-->

* Returns: {string|undefined} The short X509 verification error code, for
  example `'CERT_HAS_EXPIRED'` or `'HOSTNAME_MISMATCH'`, or `undefined` if the
  peer's chain verified.

A peer that presented no certificate at all reports
`'UNABLE_TO_GET_ISSUER_CERT'`, so this can be used to distinguish "no
certificate" from "a certificate that failed to verify".

The chain is verified even when `rejectUnauthorized` is `false`; the result is
simply not enforced. That makes these two properties the way to apply a custom
authorization policy:

```mjs
import { connect } from 'node:dtls';

const session = connect('192.0.2.1', 4433, {
  ca: [caCert],
  servername: 'example.com',
  rejectUnauthorized: false,
});
session.onerror = console.error;

await session.opened;

if (!session.authorized && session.authorizationError !== 'CERT_HAS_EXPIRED') {
  await session.close();
}
```

### `session.alpnProtocol`

* Returns: {string|undefined} The negotiated ALPN protocol, or `undefined` if
  ALPN was not used.

If a server has `alpn` configured and a client offers only protocols the
server does not support, the server sends a fatal `no_application_protocol`
alert and the handshake fails, as required by [RFC 7301][] section 3.2. A
server with no `alpn` configured declines the extension instead, and the
handshake completes with no protocol negotiated.

### `session.srtpProfile`

* Returns: {string|undefined} The negotiated SRTP protection profile name.

### `session.stats`

<!-- YAML
added: v26.9.0
-->

* Type: {DTLSSession.Stats}

The statistics collected for this session. Read only. The stats object is
live and updated as data flows through the session.

### `session.mtu`

<!-- YAML
added: REPLACEME
-->

* Type: {number|undefined}

The largest datagram, in bytes, that this session builds handshake records
to fit. It starts as the `mtu` option of [`dtls.connect()`][], or for a
server session that of [`dtls.listen()`][]. `undefined` once the session is
closed or destroyed.

Set it when the path MTU is learned while the session is open, from the
application's knowledge of the network or a path MTU discovery mechanism of
its own. It can be set at any point before the session is closed, including
before the handshake completes, and takes an integer between 256 and 65535,
like the option. Setting it on a closed or destroyed session throws
`ERR_INVALID_STATE`. See [MTU considerations][].

### `session.exportKeyingMaterial(length, label[, context])`

* `length` {number} Number of bytes to export. Must be an integer between
  `1` and `65536`.
* `label` {string} The label for the exported keying material.
* `context` {Buffer} Optional context value.
* Returns: {Buffer}

Exports keying material from the DTLS session, as defined in
[RFC 5705][]. This is commonly used with DTLS-SRTP to derive
encryption keys for media streams.

Throws `ERR_OUT_OF_RANGE` if `length` is outside the accepted range. The upper
bound is not imposed by [RFC 5705][]; it exists so that a caller cannot request
an arbitrarily large allocation, and is far above what any defined exporter
needs (DTLS-SRTP uses 60 bytes).

Under DTLS 1.3 the exporter is HKDF based and cannot produce more than 255
times the cipher suite's hash length: 8160 bytes with a SHA-256 suite, 12240
with SHA-384. A larger `length` throws `ERR_OUT_OF_RANGE`.

### `session.updateKey([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `requestPeer` {boolean} Ask the peer to update its sending keys as
    well. **Default:** `true`.
* Returns: {Promise} Fulfills with `undefined` when the update is complete.

Sends a DTLS 1.3 KeyUpdate, replacing this side's sending keys. See
[Key updates][].

With `requestPeer` the KeyUpdate asks the peer to send one of its own, so the
keys in both directions are replaced, and the promise fulfills once the peer
has acknowledged the KeyUpdate and sent its own. That is the default because
the two directions' limits are independent, and the integrity limit concerns
the keys a session receives with, which only its peer can replace. Without
it, only this side's sending keys change and the promise fulfills once the
peer has acknowledged the KeyUpdate.

Only one update can be in progress at a time: another call before the
promise settles throws `ERR_INVALID_STATE`, as [RFC 9147][] section 8 forbids
a second KeyUpdate before the first is acknowledged. A call made while an
automatic update is in progress (see [AEAD usage limits][]) does not throw:
that update replaces the keys in both directions, and the promise fulfills
when it completes. Nor does a call made while the session's answer to its
peer's update, or its last handshake message, is waiting for its
acknowledgement: the update starts once the acknowledgement arrives.

The promise rejects if the session is closed, destroyed or fails first.
[`sessionStats.keyUpdatesSent`][] and [`sessionStats.keyUpdatesReceived`][]
count the KeyUpdate messages in each direction.

Throws `ERR_INVALID_STATE` before the handshake completes, once the session
is closed or destroyed, and for a DTLS 1.2 session: DTLS 1.2 has no
KeyUpdate message, and renegotiation is not supported.

### Callback properties

#### `session.onmessage`

* {Function}
  * `data` {Buffer}

Set to receive application data from the peer.

#### `session.onerror`

<!-- YAML
added: v26.9.0
changes:
  - version: v27.0.0-alpha.0.4.0
    pr-url: https://github.com/nodejs/node/pull/68039
    description: Setting a handler marks `session.opened` and
                 `session.closed` as handled. Without one, an unobserved
                 failure is an unhandled rejection.
-->

* {Function}
  * `error` {Error}

Set to be told when the session fails, during the handshake or after it.
Once the handler returns, the session is destroyed, and `session.closed`, and
`session.opened` if the handshake had not completed, reject with the same
error.

Setting the handler to a function also marks [`session.opened`][] and
[`session.closed`][] as handled, so their rejections are not reported as
unhandled rejections when nothing observes them. Removing the handler later
does not undo that. A server should set it on every session, or observe each
session's promises; see [Session failures][].

#### `session.onhandshake`

* {Function}
  * `protocol` {string}

Set to receive handshake completion notifications.

#### `session.onkeylog`

* {Function}
  * `line` {string}

Set to receive TLS key log lines (for debugging with Wireshark).

#### `session.onsessionticket`

<!-- YAML
added: v27.0.0-alpha.0.3.0
-->

* {Function}
  * `ticket` {Buffer} The same value [`session.session`][] returns.

Set on a client session to be told each time it has a session that a later
connection can resume. Under DTLS 1.2 that is once, as the handshake
completes. Under DTLS 1.3 it is once for each ticket the server sends after
the handshake. A Node.js server sends two, the second once the client has
acknowledged the first, or one after a resumption. Set it before awaiting
`session.opened`. Never called on a server session.

### `session[Symbol.asyncDispose]()`

Equivalent to calling `session.close()`.

## Class: `DTLSSession.Stats`

<!-- YAML
added: v26.9.0
-->

A view of the collected statistics for a session.

### `sessionStats.createdAt`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} A timestamp indicating when the session was created. Read only.

### `sessionStats.destroyedAt`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} A timestamp indicating when the session was destroyed. Read only.

### `sessionStats.closingAt`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} A timestamp indicating when `close()` was called. Read only.

### `sessionStats.handshakeCompletedAt`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} A timestamp indicating when the DTLS handshake completed. Read only.

### `sessionStats.bytesReceived`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of application data bytes received. Read only.

### `sessionStats.bytesSent`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of application data bytes sent. Read only.

### `sessionStats.messagesReceived`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of application messages received. Read only.

### `sessionStats.messagesSent`

<!-- YAML
added: v26.9.0
-->

* Type: {bigint} The total number of application messages sent. Read only.

### `sessionStats.retransmitCount`

<!-- YAML
added: v26.9.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68553
    description: Also counts retransmissions of DTLS 1.3 KeyUpdate messages.
-->

* Type: {bigint} The total number of DTLS handshake retransmissions, and
  under DTLS 1.3 of KeyUpdate messages awaiting acknowledgement (see
  [`session.updateKey()`][]). Read only.

### `sessionStats.keyUpdatesSent`

<!-- YAML
added: REPLACEME
-->

* Type: {bigint} The number of DTLS 1.3 KeyUpdate messages this session has
  sent, counting each once however often it was retransmitted. Includes those
  answering a peer's request. Read only.

### `sessionStats.keyUpdatesReceived`

<!-- YAML
added: REPLACEME
-->

* Type: {bigint} The number of DTLS 1.3 KeyUpdate messages this session has
  received from its peer. Read only.

### `sessionStats.recordsRejected`

<!-- YAML
added: REPLACEME
-->

* Type: {bigint} The number of protected records this session has read and
  discarded without authenticating them: forgeries, corrupted records,
  duplicates and replays. This is the count the integrity limit applies to,
  totalled over every key; see [AEAD usage limits][]. Read only.

### `sessionStats.isConnected`

<!-- YAML
added: v26.9.0
-->

* Type: {boolean}

`true` if the stats object is still connected to the underlying session.
Once the session is destroyed, the stats become a stale snapshot.

## DTLS-SRTP example

DTLS-SRTP is used by WebRTC for media encryption. The DTLS handshake
negotiates the SRTP protection profile and provides keying material.

```mjs
import { listen, connect } from 'node:dtls';
import { readFileSync } from 'node:fs';

// Server with SRTP
const server = listen((session) => {
  session.onerror = console.error;
  session.onhandshake = () => {
    console.log('SRTP profile:', session.srtpProfile);
    const keys = session.exportKeyingMaterial(
      60,
      'EXTRACTOR-dtls_srtp',
    );
    console.log('SRTP keying material:', keys);
  };
}, {
  cert: readFileSync('server-cert.pem'),
  key: readFileSync('server-key.pem'),
  port: 5004,
  srtp: 'SRTP_AES128_CM_SHA1_80:SRTP_AEAD_AES_128_GCM',
});

// Client with SRTP
const session = connect('127.0.0.1', 5004, {
  rejectUnauthorized: false,
  srtp: 'SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80',
});
session.onerror = console.error;

await session.opened;
console.log('Negotiated SRTP:', session.srtpProfile);
const keys = session.exportKeyingMaterial(60, 'EXTRACTOR-dtls_srtp');
```

## MTU considerations

Since libuv does not currently support path MTU discovery, the DTLS module
uses a conservative default MTU of 1200 bytes. This value works across
virtually all network paths but may be suboptimal for local networks.

This bounds the UDP payload, not the application payload: a record carries
somewhat less once its header and MAC are accounted for. It bounds the
handshake messages DTLS fragments, including those sent after the handshake
such as DTLS 1.3 acknowledgements, KeyUpdates and resumption tickets. It
does not bound [`session.send()`][], which is limited by the DTLS record size
instead.

Each session takes the MTU of its endpoint when it is created, and
[`session.mtu`][] changes it for that session from then on. A change applies
to every handshake record written afterwards, in both protocol versions:

* Records already sent are not affected.
* A flight retransmitted after the change is fragmented again to the new
  MTU, since DTLS keeps each message whole and fragments it each time it is
  sent. So a smaller MTU set because a flight is not getting through also
  applies to that flight's next retransmission.
* A server session is announced to the [`dtls.listen()`][] callback before
  it writes its first flight, so setting `session.mtu` in the callback
  shapes that flight.
* Application data is unaffected: each [`session.send()`][] is one record,
  however large.

The MTU can be configured via the `mtu` option:

```mjs
// For a local network where you know the path MTU
const endpoint = listen(callback, {
  // ...
  mtu: 1400,
});
```

The minimum allowed MTU is 256 bytes. The maximum is 65535.

[AEAD usage limits]: #aead-usage-limits
[Denial of service]: #denial-of-service
[Handshake timeout]: #handshake-timeout
[Idle timeout]: #idle-timeout
[Key updates]: #key-updates
[Known issues]: #known-issues
[MTU considerations]: #mtu-considerations
[PSK hash]: #psk-hash
[Permission Model]: permissions.md#permission-model
[Pre-shared keys]: #pre-shared-keys
[Protocol versions]: #protocol-versions
[RFC 5705]: https://www.rfc-editor.org/rfc/rfc5705
[RFC 6347]: https://www.rfc-editor.org/rfc/rfc6347
[RFC 7301]: https://www.rfc-editor.org/rfc/rfc7301
[RFC 8446]: https://www.rfc-editor.org/rfc/rfc8446
[RFC 8996]: https://www.rfc-editor.org/rfc/rfc8996
[RFC 9146]: https://www.rfc-editor.org/rfc/rfc9146
[RFC 9147]: https://www.rfc-editor.org/rfc/rfc9147
[RFC 9325]: https://www.rfc-editor.org/rfc/rfc9325
[Retransmission]: #retransmission
[Server Name Indication]: #server-name-indication
[Session failures]: #session-failures
[Session resumption]: #session-resumption
[`--unhandled-rejections`]: cli.md#--unhandled-rejectionsmode
[`DTLSEndpoint`]: #class-dtlsendpoint
[`DTLSSecureContext`]: #class-dtlssecurecontext
[`ERR_DTLS_CONFIDENTIALITY_LIMIT`]: errors.md#err_dtls_confidentiality_limit
[`ERR_DTLS_INTEGRITY_LIMIT`]: errors.md#err_dtls_integrity_limit
[`ERR_INVALID_ARG_VALUE`]: errors.md#err_invalid_arg_value
[`X509Certificate`]: crypto.md#class-x509certificate
[`dtls.connect()`]: #dtlsconnecthost-port-options
[`dtls.createSecureContext()`]: #dtlscreatesecurecontextoptions
[`dtls.listen()`]: #dtlslistencallback-options
[`endpoint.close()`]: #endpointclose
[`endpoint.closed`]: #endpointclosed
[`endpoint.destroy()`]: #endpointdestroyerror
[`endpoint.onerror`]: #endpointonerror
[`endpointStats.serverRefusedCount`]: #endpointstatsserverrefusedcount
[`endpointStats.serverRejectedCount`]: #endpointstatsserverrejectedcount
[`handshakeTimeout`]: #handshake-timeout
[`session.authorizationError`]: #sessionauthorizationerror
[`session.authorized`]: #sessionauthorized
[`session.close()`]: #sessionclose
[`session.closed`]: #sessionclosed
[`session.destroy()`]: #sessiondestroyerror
[`session.exportKeyingMaterial()`]: #sessionexportkeyingmateriallength-label-context
[`session.mtu`]: #sessionmtu
[`session.onerror`]: #sessiononerror
[`session.onkeylog`]: #sessiononkeylog
[`session.onsessionticket`]: #sessiononsessionticket
[`session.opened`]: #sessionopened
[`session.peerX509Certificate`]: #sessionpeerx509certificate
[`session.reused`]: #sessionreused
[`session.send()`]: #sessionsenddata
[`session.session`]: #sessionsession
[`session.updateKey()`]: #sessionupdatekeyoptions
[`sessionStats.keyUpdatesReceived`]: #sessionstatskeyupdatesreceived
[`sessionStats.keyUpdatesSent`]: #sessionstatskeyupdatessent
[`sessionStats.recordsRejected`]: #sessionstatsrecordsrejected
[`sessionStats.retransmitCount`]: #sessionstatsretransmitcount
[`tls.TLSSocket.getPeerCertificate()`]: tls.md#tlssocketgetpeercertificatedetailed
[`tls.TLSSocket.getPeerX509Certificate()`]: tls.md#tlssocketgetpeerx509certificate
[`tls.createSecureContext()`]: tls.md#tlscreatesecurecontextoptions
[`tls.createServer()`]: tls.md#tlscreateserveroptions-secureconnectionlistener
