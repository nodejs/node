'use strict';

// The stream of a HEAD request is complete as soon as the headers are sent, but
// it stays open until the response is ended or destroyed, or until the session
// is closed. Everything that is written to the response is ignored.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { once } = require('events');
const http2 = require('http2');
const { pipeline, Readable } = require('stream');
const { setImmediate } = require('timers/promises');

// Resolves once the client has received all of the responses.
async function test(handler, requests = 1, body) {
  const server = http2.createServer(common.mustCall((req, res) => {
    handler(res, client, req);
  }, requests));
  await once(server.listen(0), 'listening');
  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('close', common.mustCall(() => server.close()));

  const closed = [];
  for (let i = 0; i < requests; i++) {
    const req = client.request({ ':method': 'HEAD' }, { endStream: !body });
    if (body)
      req.end(body);
    req.on('response', common.mustCall());
    closed.push(once(req.resume(), 'close'));
  }
  await Promise.all(closed);
  return client;
}

(async () => {
  // A body that is piped into the response is ignored.
  {
    await test((res, client) => {
      const source = Readable.from(['a', 'b', 'c'].map(Buffer.from));
      res.on('finish', common.mustCall());
      res.on('close', common.mustCall(() => client.close()));
      pipeline(source, res, common.mustSucceed());
    });
  }

  // So is one that is written after the client has received the response. The
  // stream is destroyed when the response ends.
  {
    let response;
    const client = await test((res) => {
      response = res;
      res.writeHead(200);
    });
    const { stream } = response;
    assert.strictEqual(stream.closed, true);
    assert.strictEqual(stream.destroyed, false);
    response.on('finish', common.mustCall());
    response.on('close', common.mustCall(() => client.close()));
    stream.on('close', common.mustCall());
    assert.strictEqual(response.write('a', common.mustSucceed()), true);
    response.end('b', common.mustCall());
    assert.strictEqual(stream.destroyed, true);
  }

  // The response is destroyed after the client has received it.
  {
    let response;
    const client = await test((res) => {
      response = res;
      res.on('finish', common.mustNotCall());
      res.on('close', common.mustCall(() => client.close()));
      res.writeHead(200);
    });
    response.destroy();
    response.destroy();
  }

  // Reading the request body after the client has received the response does
  // not close the response.
  {
    let request;
    let response;
    const client = await test((res, client, req) => {
      // With a listener for 'readable', the body is not dumped.
      request = req.on('readable', () => {});
      response = res;
      res.writeHead(200);
    }, 1, 'body');
    response.on('close', common.mustCall(() => client.close()));
    assert.strictEqual((await request.toArray()).join(''), 'body');
    await setImmediate();
    assert.strictEqual(response.closed, false);
    response.end();
  }

  // A stream that is used directly does not wait for the response.
  {
    await test((res, client) => {
      res.on('close', common.mustCall(() => client.close()));
      res.stream.respond({ ':status': 200 });
    });
  }

  // A session that is closed gracefully waits for the response.
  {
    let response;
    const client = await test((res) => {
      response = res;
      res.writeHead(200);
    });
    const { session } = response.stream;
    session.close();
    await setImmediate();
    assert.strictEqual(session.destroyed, false);
    response.on('finish', common.mustCall());
    response.on('close', common.mustCall());
    session.on('close', common.mustCall());
    response.end();
    await once(client, 'close');
  }

  // The responses are still open when the client goes away.
  {
    let open = 0;
    const requests = 20;
    const client = await test((res) => {
      open++;
      res.on('finish', common.mustNotCall());
      res.on('close', common.mustCall(() => open--));
      res.writeHead(200);
    }, requests);
    assert.strictEqual(open, requests);
    client.destroy();
  }

  // A source that never ends is destroyed with the session.
  {
    const client = await test((res) => {
      const source = new Readable({ read() {} });
      source.push('a');
      source.on('close', common.mustCall());
      pipeline(source, res, common.mustCall((err) => {
        assert.strictEqual(err.code, 'ERR_STREAM_PREMATURE_CLOSE');
      }));
      res.flushHeaders();
    });
    client.destroy();
  }
})().then(common.mustCall());
