'use strict';

// The writable side of a HEAD stream is finished as soon as the stream is
// created. That must not drain a request body that the application has not
// started to read yet. A body that nobody reads is drained after the response.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { once } = require('events');
const http2 = require('http2');
const { text } = require('stream/consumers');
const { promisify } = require('util');

const body = 'x'.repeat(64 * 1024);  // Does not fit in the window.

async function test(event, handler) {
  const server = http2.createServer({ settings: { initialWindowSize: 1024 } });
  await once(server.listen(0), 'listening');
  const client = http2.connect(`http://localhost:${server.address().port}`);
  await once(client, 'remoteSettings');

  const request = client.request({
    ':method': 'HEAD',
    'content-length': body.length,
  }, { endStream: false });
  const closed = once(request.resume(), 'close');
  const [req, res] = await once(server, event);
  request.end(body);
  // The server has handled everything sent so far once it replies to the ping.
  await promisify(client.ping).call(client);
  await handler(req, event === 'request' ? res : req);
  await closed;
  assert.strictEqual(request.rstCode, 0);

  client.close();
  await promisify(server.close).call(server);
}

(async () => {
  // The body is read before the response is sent.
  await test('stream', async (stream) => {
    assert.strictEqual(await text(stream), body);
    stream.respond();
  });
  await test('request', async (req, res) => {
    assert.strictEqual(await text(req), body);
    res.end();
  });

  // The application starts reading right after it has sent the headers.
  await test('stream', async (stream) => {
    stream.respond();
    assert.strictEqual(await text(stream), body);
  });
  await test('request', async (req, res) => {
    res.writeHead(200);
    assert.strictEqual(await text(req), body);
    res.end();
  });

  // Nobody reads the body.
  await test('stream', async (stream) => stream.respond());
  await test('stream', async (stream) => {
    stream.respond({}, { waitForTrailers: true });
    stream.on('wantTrailers', common.mustCall(() => stream.sendTrailers({})));
  });
  await test('request', async (req, res) => res.writeHead(200));
  await test('request', async (req, res) => res.end());
})().then(common.mustCall());
