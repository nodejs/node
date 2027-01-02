'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const https = require('https');
const net = require('net');
const tls = require('tls');
const fixtures = require('../common/fixtures');

// An HTTPS keep-alive socket must not be reused while a further response is
// already buffered in the TLS layer, i.e. read from the network but not yet
// decrypted and delivered to the HTTP parser.

const key = fixtures.readKey('agent1-key.pem');
const cert = fixtures.readKey('agent1-cert.pem');

function response(body) {
  return 'HTTP/1.1 200 OK\r\n' +
         `Content-Length: ${body.length}\r\n\r\n${body}`;
}

function createTestServer(mode) {
  // A TCP proxy sits in front of the TLS server. While the server writes the
  // two responses for /req1 the proxy holds them back, then forwards both TLS
  // records with a single write so that the client reads them together.
  const state = { hold: false, flush: null };

  const tlsServer = tls.createServer({ key, cert }, (socket) => {
    socket.on('error', () => {});
    let buf = '';
    socket.on('data', (chunk) => {
      buf += chunk.toString('latin1');
      let sep;
      while ((sep = buf.indexOf('\r\n\r\n')) !== -1) {
        const head = buf.slice(0, sep);
        buf = buf.slice(sep + 4);
        const target = /^GET (\S+) HTTP\/1\.1/.exec(head)?.[1];
        if (!target) continue;

        if (target === '/req1' && mode !== 'clean') {
          state.hold = true;
          socket.write(response(mode === 'large' ? 'a'.repeat(16384) : 'req1'));
          socket.write(response(mode === 'large' ? 'u'.repeat(300) : 'extra'),
                       () => setTimeout(state.flush, common.platformTimeout(50)));
        } else {
          socket.write(response(`ok:${target}`));
        }
      }
    });
  });

  const proxy = net.createServer((client) => {
    const upstream = net.connect(tlsServer.address().port, '127.0.0.1');
    const held = [];
    state.flush = () => {
      state.hold = false;
      client.write(Buffer.concat(held));
      held.length = 0;
    };
    client.on('error', () => {});
    upstream.on('error', () => {});
    client.pipe(upstream);
    upstream.on('data', (chunk) => {
      if (state.hold) held.push(chunk);
      else client.write(chunk);
    });
    upstream.on('end', () => client.end());
    client.on('close', () => upstream.destroy());
  });

  return {
    async listen() {
      await new Promise((resolve) => tlsServer.listen(0, '127.0.0.1', resolve));
      await new Promise((resolve) => proxy.listen(0, '127.0.0.1', resolve));
      return proxy.address().port;
    },
    async close() {
      await new Promise((resolve) => proxy.close(resolve));
      await new Promise((resolve) => tlsServer.close(resolve));
    },
  };
}

function request(port, agent, path) {
  return new Promise((resolve, reject) => {
    let socket;
    const req = https.get({
      host: '127.0.0.1',
      port,
      path,
      agent,
      rejectUnauthorized: false,
    }, (res) => {
      let body = '';
      res.setEncoding('utf8');
      res.on('data', (chunk) => { body += chunk; });
      res.on('end', () => resolve({ body, socket }));
    });
    req.on('socket', (s) => { socket = s; });
    req.on('error', reject);
  });
}

async function runCase(mode, queued) {
  const server = createTestServer(mode);
  const port = await server.listen();
  const agent = new https.Agent({
    keepAlive: true,
    maxSockets: queued ? 1 : Infinity,
  });

  try {
    let r1, r2;
    if (queued) {
      [r1, r2] = await Promise.all([
        request(port, agent, '/req1'),
        request(port, agent, '/req2'),
      ]);
    } else {
      r1 = await request(port, agent, '/req1');
      r2 = await request(port, agent, '/req2');
    }

    assert.strictEqual(r2.body, 'ok:/req2');
    if (mode === 'clean') {
      assert.strictEqual(r1.body, 'ok:/req1');
      assert.strictEqual(r2.socket, r1.socket);
    } else {
      assert.strictEqual(r1.body, mode === 'large' ? 'a'.repeat(16384) : 'req1');
      assert.notStrictEqual(r2.socket, r1.socket);
    }
  } finally {
    agent.destroy();
    await server.close();
  }
}

(async () => {
  for (const mode of ['clean', 'short', 'large']) {
    await runCase(mode, false);
    await runCase(mode, true);
  }
})().then(common.mustCall());
