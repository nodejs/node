'use strict';
const common = require('../common');
const assert = require('assert');
const dc = require('diagnostics_channel');
const http = require('http');
const net = require('net');
const { once } = require('events');

// Verify HTTP/1.1 body framing for DELETE requests:
// - Empty DELETE requests omit Content-Length and Transfer-Encoding.
// - Non-empty DELETE requests via req.end(body) send Content-Length.
// - Streamed DELETE requests via req.write(chunk), req.flushHeaders(), or
//   Expect: 100-continue send Transfer-Encoding: chunked.
// - Array-form options.headers (flat and pairs), explicit framing headers,
//   removed headers, setDefaultHeaders: false, trailers, strictContentLength,
//   useChunkedEncodingByDefault opt-out, and keep-alive reuse work correctly.

function sendRequest(port, options, sendBody) {
  return new Promise((resolve, reject) => {
    const req = http.request({ port, ...options }, (res) => {
      const chunks = [];
      res.on('data', (chunk) => chunks.push(chunk));
      res.on('end', () => {
        try {
          resolve(JSON.parse(Buffer.concat(chunks).toString()));
        } catch (err) {
          reject(err);
        }
      });
    });
    req.on('error', reject);
    sendBody(req);
  });
}

async function captureRawRequest(optionsFn, sendBody, isComplete) {
  let rawRequest = '';
  const rawServer = net.createServer((socket) => {
    socket.on('data', (chunk) => {
      rawRequest += chunk.toString('latin1');
      if (isComplete(rawRequest)) {
        socket.end('HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n');
      }
    });
  });
  rawServer.listen(0);
  await once(rawServer, 'listening');
  const rawPort = rawServer.address().port;
  try {
    await new Promise((resolve, reject) => {
      const req = http.request({ port: rawPort, ...optionsFn(rawPort) }, (res) => {
        res.resume();
        res.on('end', resolve);
      });
      req.on('error', reject);
      sendBody(req);
    });
    return rawRequest;
  } finally {
    rawServer.close();
  }
}

(async () => {
  let connectionCount = 0;
  const server = http.createServer((req, res) => {
    const chunks = [];
    req.on('data', (chunk) => chunks.push(chunk));
    req.on('end', () => {
      res.setHeader('Content-Type', 'application/json');
      res.end(JSON.stringify({
        method: req.method,
        url: req.url,
        headers: req.headers,
        rawHeaders: req.rawHeaders,
        trailers: req.trailers,
        body: Buffer.concat(chunks).toString('utf8'),
      }));
    });
  });
  server.on('connection', () => {
    connectionCount++;
  });

  server.listen(0);
  await once(server, 'listening');
  const { port } = server.address();

  try {
    // 1. DELETE with req.end(jsonString) sends Content-Length and delivers body.
    {
      const payload = JSON.stringify({
        kind: 'DeleteOptions',
        preconditions: { uid: 'abc-123' },
      });
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/end-json' },
        (req) => req.end(payload)
      );
      assert.strictEqual(result.method, 'DELETE');
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['content-length'], String(Buffer.byteLength(payload)));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    // 2. DELETE with multi-byte UTF-8, Buffer, Uint8Array, hex, latin1, utf16le.
    {
      const payload = 'café-payload-✓';
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/end-utf8' },
        (req) => req.end(payload)
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['content-length'], String(Buffer.byteLength(payload)));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const buf = Buffer.from('buffer-body');
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/end-buffer' },
        (req) => req.end(buf)
      );
      assert.strictEqual(result.body, 'buffer-body');
      assert.strictEqual(result.headers['content-length'], String(buf.byteLength));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const bytes = new Uint8Array(Buffer.from('uint8-body'));
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/end-uint8' },
        (req) => req.end(bytes)
      );
      assert.strictEqual(result.body, 'uint8-body');
      assert.strictEqual(result.headers['content-length'], String(bytes.byteLength));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/end-hex' },
        (req) => req.end('68656c6c6f', 'hex')
      );
      assert.strictEqual(result.body, 'hello');
      assert.strictEqual(result.headers['content-length'], '5');
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const raw = await captureRawRequest(
        () => ({ method: 'DELETE', path: '/end-utf16le', agent: false }),
        (req) => req.end('hi', 'utf16le'),
        (data) => data.includes('\r\n\r\n') && data.split('\r\n\r\n')[1].length >= 4
      );
      const [head, body] = raw.split('\r\n\r\n');
      assert.match(head, /^Content-Length: 4$/m);
      assert.strictEqual(Buffer.from(body, 'latin1').toString('utf16le'), 'hi');
    }

    {
      const raw = await captureRawRequest(
        () => ({ method: 'DELETE', path: '/end-latin1', agent: false }),
        (req) => req.end('caf\xe9', 'latin1'),
        (data) => data.includes('\r\n\r\n') && data.split('\r\n\r\n')[1].length >= 4
      );
      const [head, body] = raw.split('\r\n\r\n');
      assert.match(head, /^Content-Length: 4$/m);
      assert.strictEqual(body, 'caf\xe9');
    }

    // 3. DELETE with streamed req.write() + req.end() uses chunked encoding.
    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/stream-write-end' },
        (req) => {
          req.write('first-');
          req.write('second');
          req.end();
        }
      );
      assert.strictEqual(result.body, 'first-second');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/stream-write-end-chunk' },
        (req) => {
          req.write('part1-');
          req.end('part2');
        }
      );
      assert.strictEqual(result.body, 'part1-part2');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // 4. DELETE with zero-length write() commits chunked framing before end().
    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/stream-empty-first' },
        (req) => {
          req.write('');
          req.write('after-empty');
          req.end();
        }
      );
      assert.strictEqual(result.body, 'after-empty');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/stream-empty-only' },
        (req) => {
          req.write('');
          req.end();
        }
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // 5. Empty DELETE requests must not send Content-Length or Transfer-Encoding.
    for (const [label, fn] of [
      ['no-arg', (req) => req.end()],
      ['empty-string', (req) => req.end('')],
      ['empty-buffer', (req) => req.end(Buffer.alloc(0))],
      ['empty-base64', (req) => req.end('   ', 'base64')],
    ]) {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: `/empty-${label}` },
        fn
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    // Verify byte-for-byte wire output for empty DELETE.
    {
      const raw = await captureRawRequest(
        () => ({ method: 'DELETE', path: '/empty-raw', agent: false }),
        (req) => req.end(),
        (data) => data.endsWith('\r\n\r\n')
      );
      const lower = raw.toLowerCase();
      assert.ok(!lower.includes('content-length'), raw);
      assert.ok(!lower.includes('transfer-encoding'), raw);
      assert.strictEqual(raw.split('\r\n\r\n')[1], '');
    }

    // 6. Array-form options.headers (flat and pairs) frame DELETE bodies properly.
    {
      const flatHeaders = ['Host', `localhost:${port}`, 'X-Dup', '1', 'X-Dup', '2'];
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/array-flat-end', headers: flatHeaders },
        (req) => {
          // Mutating caller's array after construction must not affect request.
          flatHeaders.push('X-Mutated', 'bad');
          req.end('flat-body');
        }
      );
      assert.strictEqual(result.body, 'flat-body');
      assert.strictEqual(result.headers['content-length'], '9');
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
      assert.strictEqual(result.headers['x-mutated'], undefined);
      assert.ok(result.rawHeaders.includes('X-Dup'));
    }

    {
      const pairHeaders = [
        ['Host', `localhost:${port}`],
        ['X-Order', 'a'],
        ['X-Order', 'b'],
      ];
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/array-pairs-write', headers: pairHeaders },
        (req) => {
          pairHeaders[1][1] = 'mutated';
          req.write('pair-');
          req.end('body');
        }
      );
      assert.strictEqual(result.body, 'pair-body');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['x-order'], 'a, b');
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-empty',
          headers: ['Host', `localhost:${port}`],
        },
        (req) => req.end()
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-expect',
          headers: ['Host', `localhost:${port}`, 'Expect', '100-continue'],
        },
        common.mustCall((req) => {
          req.on('continue', common.mustCall(() => {
            req.end('array-continue-body');
          }));
        })
      );
      assert.strictEqual(result.body, 'array-continue-body');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // Synchronous validation of invalid array-form headers still throws on construction.
    assert.throws(() => {
      http.request({ method: 'DELETE', port, headers: ['OnlyOne'] });
    }, { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => {
      http.request({ method: 'DELETE', port, headers: ['Bad\r\nHeader', 'v'] });
    }, { code: 'ERR_INVALID_HTTP_TOKEN' });

    // Array-form DELETE keeps eager header lifecycle: headersSent is true,
    // post-construction mutations (including from diagnostics_channel) throw
    // ERR_HTTP_HEADERS_SENT, Buffer header values are frozen at construction,
    // explicit Content-Length is checked on the first write with strictContentLength,
    // Latin-1 Content-Disposition does not throw on end(body), and Expect: []
    // does not trigger chunked framing on empty DELETE.
    {
      let dcThrew = false;
      const onCreated = common.mustCall(({ request }) => {
        try {
          request.setHeader('traceparent', '00-abc');
        } catch (err) {
          assert.strictEqual(err.code, 'ERR_HTTP_HEADERS_SENT');
          dcThrew = true;
        }
      });
      dc.subscribe('http.client.request.created', onCreated);
      try {
        const bufVal = Buffer.from('abc');
        const result = await sendRequest(
          port,
          {
            method: 'DELETE',
            path: '/array-eager-lifecycle',
            headers: [
              'Host', `localhost:${port}`,
              'X-Buf', bufVal,
              'Content-Disposition', 'attachment; filename="caf\xe9"',
            ],
          },
          common.mustCall((req) => {
            bufVal.fill('d');
            assert.strictEqual(req.headersSent, true);
            assert.throws(() => req.setHeader('X-Added', '1'), {
              code: 'ERR_HTTP_HEADERS_SENT',
            });
            assert.throws(() => req.appendHeader('X-Added', '1'), {
              code: 'ERR_HTTP_HEADERS_SENT',
            });
            assert.throws(() => req.removeHeader('Host'), {
              code: 'ERR_HTTP_HEADERS_SENT',
            });
            req.end('a');
          })
        );
        assert.strictEqual(dcThrew, true);
        assert.strictEqual(result.body, 'a');
        assert.strictEqual(result.headers['content-length'], '1');
        assert.strictEqual(result.headers['x-buf'], 'abc');
        assert.strictEqual(result.headers['x-added'], undefined);
      } finally {
        dc.unsubscribe('http.client.request.created', onCreated);
      }
    }

    {
      const req = http.request({
        port,
        method: 'DELETE',
        path: '/array-strict-cl',
        headers: ['Host', `localhost:${port}`, 'Content-Length', '1'],
      });
      req.on('error', common.mustCall((err) => {
        assert.strictEqual(err.code, 'ECONNRESET');
      }));
      req.strictContentLength = true;
      assert.throws(() => req.write('abc'), {
        code: 'ERR_HTTP_CONTENT_LENGTH_MISMATCH',
      });
      req.destroy();
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-expect-empty-array',
          headers: ['Host', `localhost:${port}`, 'Expect', []],
        },
        (req) => req.end()
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-flush-then-body',
          headers: ['Host', `localhost:${port}`],
        },
        (req) => {
          req.flushHeaders();
          req.end('array-flushed');
        }
      );
      assert.strictEqual(result.body, 'array-flushed');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // Additional array-form DELETE coverage: Buffer body, empty Buffer,
    // strictContentLength with end(body), end() followed by flushHeaders(),
    // useChunkedEncodingByDefault opt-out, and setDefaultHeaders: false.
    {
      const buf = Buffer.from('array-buf');
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-end-buffer',
          headers: ['Host', `localhost:${port}`],
        },
        (req) => req.end(buf)
      );
      assert.strictEqual(result.body, 'array-buf');
      assert.strictEqual(result.headers['content-length'], String(buf.byteLength));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-end-empty-buffer',
          headers: ['Host', `localhost:${port}`],
        },
        (req) => req.end(Buffer.alloc(0))
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-strict-end',
          headers: ['Host', `localhost:${port}`],
        },
        (req) => {
          req.strictContentLength = true;
          req.end('strict-array');
        }
      );
      assert.strictEqual(result.body, 'strict-array');
      assert.strictEqual(result.headers['content-length'], '12');
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/array-end-then-flush',
          headers: ['Host', `localhost:${port}`],
        },
        (req) => {
          req.end();
          req.flushHeaders();
        }
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const raw = await captureRawRequest(
        (rawPort) => ({
          method: 'DELETE',
          path: '/array-opt-out',
          agent: false,
          headers: ['Host', `localhost:${rawPort}`],
        }),
        (req) => {
          req.useChunkedEncodingByDefault = false;
          req.end('array-opt-out-body');
        },
        (data) => data.includes('\r\n\r\narray-opt-out-body')
      );
      const head = raw.split('\r\n\r\n')[0].toLowerCase();
      assert.ok(!head.includes('content-length'), head);
      assert.ok(!head.includes('transfer-encoding'), head);
    }

    {
      const raw = await captureRawRequest(
        (rawPort) => ({
          method: 'DELETE',
          path: '/array-no-default-headers',
          agent: false,
          setDefaultHeaders: false,
          headers: ['Host', `localhost:${rawPort}`, 'Connection', 'close'],
        }),
        (req) => req.end('array-no-defaults'),
        (data) => data.includes('\r\n\r\narray-no-defaults')
      );
      const head = raw.split('\r\n\r\n')[0].toLowerCase();
      assert.ok(!head.includes('content-length'), head);
      assert.ok(!head.includes('transfer-encoding'), head);
    }

    // 7. flushHeaders() followed by write()/end(body) uses chunked framing.
    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/flush-then-write' },
        (req) => {
          req.flushHeaders();
          req.write('flushed-');
          req.end('body');
        }
      );
      assert.strictEqual(result.body, 'flushed-body');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/flush-then-end-body' },
        (req) => {
          req.flushHeaders();
          req.end('flushed-end');
        }
      );
      assert.strictEqual(result.body, 'flushed-end');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/flush-then-empty-end' },
        (req) => {
          req.flushHeaders();
          req.end();
        }
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // 8. Explicit Content-Length and explicit Transfer-Encoding are respected.
    {
      const payload = 'explicit-cl';
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/explicit-cl',
          headers: { 'Content-Length': Buffer.byteLength(payload) },
        },
        (req) => {
          req.write('explicit-');
          req.end('cl');
        }
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['content-length'], String(Buffer.byteLength(payload)));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const payload = 'explicit-te';
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/explicit-te',
          headers: { 'Transfer-Encoding': 'chunked' },
        },
        (req) => req.end(payload)
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // 9. Removing Content-Length falls back to chunked encoding for non-empty DELETE,
    // and keeps empty DELETE unframed.
    {
      const payload = 'removed-cl';
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/removed-cl' },
        (req) => {
          req.removeHeader('content-length');
          req.end(payload);
        }
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/removed-cl-empty' },
        (req) => {
          req.removeHeader('content-length');
          req.end();
        }
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // 10. setDefaultHeaders: false and explicit useChunkedEncodingByDefault = false
    // match POST behavior and do not inject framing headers.
    {
      const raw = await captureRawRequest(
        (rawPort) => ({
          method: 'DELETE',
          path: '/no-default-headers',
          agent: false,
          setDefaultHeaders: false,
          headers: {
            Host: `localhost:${rawPort}`,
            Connection: 'close',
          },
        }),
        (req) => req.end('no-framing'),
        (data) => data.includes('no-framing')
      );
      const head = raw.split('\r\n\r\n')[0].toLowerCase();
      assert.ok(!head.includes('content-length'), head);
      assert.ok(!head.includes('transfer-encoding'), head);
    }

    {
      const raw = await captureRawRequest(
        () => ({
          method: 'DELETE',
          path: '/opt-out-chunked-by-default',
          agent: false,
        }),
        (req) => {
          req.useChunkedEncodingByDefault = false;
          req.end('opt-out');
        },
        (data) => data.includes('\r\n\r\nopt-out')
      );
      const head = raw.split('\r\n\r\n')[0].toLowerCase();
      assert.ok(!head.includes('content-length'), head);
      assert.ok(!head.includes('transfer-encoding'), head);
    }

    // 11. DELETE with Trailer header uses chunked encoding and sends trailers.
    {
      const payload = 'with-trailer';
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/trailer',
          headers: { Trailer: 'X-Checksum' },
        },
        (req) => {
          req.addTrailers({ 'X-Checksum': 'deadbeef' });
          req.end(payload);
        }
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.trailers['x-checksum'], 'deadbeef');
    }

    // 12. DELETE with strictContentLength = true and req.end(body).
    {
      const payload = 'strict-cl';
      const result = await sendRequest(
        port,
        { method: 'DELETE', path: '/strict-cl' },
        (req) => {
          req.strictContentLength = true;
          req.end(payload);
        }
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['content-length'], String(Buffer.byteLength(payload)));
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    // 13. Keep-alive socket reuse after DELETE with body (verified via connectionCount).
    {
      const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
      const connectionsBefore = connectionCount;
      try {
        const res1 = await sendRequest(
          port,
          { method: 'DELETE', path: '/ka-1', agent },
          (req) => req.end('{"uid":"1"}')
        );
        assert.strictEqual(res1.body, '{"uid":"1"}');

        const res2 = await sendRequest(
          port,
          { method: 'GET', path: '/ka-2', agent },
          (req) => req.end()
        );
        assert.strictEqual(res2.method, 'GET');
        assert.strictEqual(res2.url, '/ka-2');

        const res3 = await sendRequest(
          port,
          { method: 'DELETE', path: '/ka-3', agent },
          (req) => {
            req.write('chunk-a-');
            req.end('chunk-b');
          }
        );
        assert.strictEqual(res3.body, 'chunk-a-chunk-b');

        const res4 = await sendRequest(
          port,
          { method: 'GET', path: '/ka-4', agent },
          (req) => req.end()
        );
        assert.strictEqual(res4.method, 'GET');
        assert.strictEqual(res4.url, '/ka-4');

        // All 4 requests must have reused a single TCP connection.
        assert.strictEqual(connectionCount - connectionsBefore, 1);
      } finally {
        agent.destroy();
      }
    }

    // 14. DELETE with Expect: 100-continue (both with body and empty end).
    {
      const payload = 'continue-body';
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/expect-continue',
          headers: { Expect: '100-continue' },
        },
        common.mustCall((req) => {
          req.on('continue', common.mustCall(() => {
            req.end(payload);
          }));
        })
      );
      assert.strictEqual(result.body, payload);
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/expect-continue-empty',
          headers: { Expect: '100-continue' },
        },
        common.mustCall((req) => {
          req.on('continue', common.mustCall(() => {
            req.end();
          }));
        })
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['transfer-encoding'], 'chunked');
      assert.strictEqual(result.headers['content-length'], undefined);
    }

    // Object-form Expect: [] emits no Expect header and must keep empty DELETE unframed,
    // while still framing non-empty DELETE bodies.
    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/object-expect-empty-array',
          headers: { Expect: [] },
        },
        (req) => req.end()
      );
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.headers['content-length'], undefined);
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }

    {
      const result = await sendRequest(
        port,
        {
          method: 'DELETE',
          path: '/object-expect-empty-array-body',
          headers: { Expect: [] },
        },
        (req) => req.end('body-after-empty-expect')
      );
      assert.strictEqual(result.body, 'body-after-empty-expect');
      assert.strictEqual(result.headers['content-length'], '23');
      assert.strictEqual(result.headers['transfer-encoding'], undefined);
    }
  } finally {
    server.close();
  }
})().then(common.mustCall());
