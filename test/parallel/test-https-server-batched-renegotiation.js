'use strict';
const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const { isBoringSSL } = require('../common/crypto');
if (isBoringSSL) {
  require('../common/boringssl').testRenegotiationUnsupported();
  return;
}

const assert = require('assert');
const https = require('https');
const tls = require('tls');
const fixtures = require('../common/fixtures');

// Batched HTTPS servers refuse renegotiation like tls.Server: always without
// allowRenegotiation, and past tls.CLIENT_RENEG_LIMIT with it.

common.expectWarning({
  ExperimentalWarning:
    'https.createServer() batched option is an experimental feature and ' +
    'might change at any time',
  // The other uses of renegotiation below share this deprecation code.
  DeprecationWarning: [
    'tls.CLIENT_RENEG_LIMIT and tls.CLIENT_RENEG_WINDOW are deprecated, as ' +
    'TLS renegotiation is deprecated.',
    'DEP0213',
  ],
});

// Renegotiation as a protocol feature was dropped after TLS1.2.
tls.DEFAULT_MAX_VERSION = 'TLSv1.2';
tls.CLIENT_RENEG_LIMIT = 2;

const tlsOptions = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

assert.throws(() => https.createServer({
  batched: true,
  ...tlsOptions,
  allowRenegotiation: 'yes',
}), { code: 'ERR_INVALID_ARG_TYPE' });

async function start(options, handler) {
  const server = https.createServer({ batched: true, ...tlsOptions, ...options },
                                    handler);
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  return { server, port: server.address().port };
}

function stop(server) {
  return new Promise((resolve) => {
    server.closeAllConnections();
    server.close(resolve);
  });
}

function connect(port) {
  return new Promise((resolve) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
      allowRenegotiation: true,
    }, () => resolve(socket));
  });
}

// Sends a request and resolves with the body of the response.
function request(socket) {
  return new Promise((resolve) => {
    let text = '';
    socket.setEncoding('latin1');
    socket.on('data', function ondata(chunk) {
      text += chunk;
      if (!text.endsWith('\r\n\r\nok')) return;
      socket.removeListener('data', ondata);
      resolve('ok');
    });
    socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
  });
}

function renegotiate(socket) {
  return new Promise((resolve, reject) => {
    socket.renegotiate({}, (err) => (err ? reject(err) : resolve()));
  });
}

async function refusedByDefault() {
  const { server, port } = await start({}, common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.on('tlsClientError', common.mustNotCall());
  const socket = await connect(port);
  assert.strictEqual(await request(socket), 'ok');
  const error = new Promise((resolve) => socket.on('error', resolve));
  const closed = new Promise((resolve) => socket.on('close', resolve));
  socket.renegotiate({}, common.mustNotCall());
  assert.strictEqual((await error).code, 'ERR_SSL_NO_RENEGOTIATION');
  await closed;
  await stop(server);
}

async function limitedWhenAllowed() {
  const { server, port } = await start({
    allowRenegotiation: true,
  }, common.mustCall((req, res) => {
    res.end('ok');
  }, 2));
  server.on('secureConnection', common.mustCall((socket) => {
    socket.on('error', common.mustCallAtLeast((err) => {
      assert.strictEqual(err.code, 'ERR_TLS_SESSION_ATTACK');
    }));
  }));
  const attack = new Promise((resolve) => {
    server.on('tlsClientError', common.mustCall(resolve));
  });
  const socket = await connect(port);
  assert.strictEqual(await request(socket), 'ok');
  for (let i = 0; i < tls.CLIENT_RENEG_LIMIT; i++) await renegotiate(socket);
  // The connection is still in use.
  assert.strictEqual(await request(socket), 'ok');

  const closed = new Promise((resolve) => socket.on('close', resolve));
  socket.on('error', () => {});
  socket.renegotiate({}, () => {});
  assert.strictEqual((await attack).code, 'ERR_TLS_SESSION_ATTACK');
  await closed;
  await stop(server);
}

// Renegotiations count within tls.CLIENT_RENEG_WINDOW seconds only.
async function countedPerWindow() {
  tls.CLIENT_RENEG_WINDOW = 0;
  const { server, port } = await start({
    allowRenegotiation: true,
  }, common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.on('tlsClientError', common.mustNotCall());
  const socket = await connect(port);
  for (let i = 0; i < tls.CLIENT_RENEG_LIMIT + 2; i++) await renegotiate(socket);
  assert.strictEqual(await request(socket), 'ok');
  socket.destroy();
  await stop(server);
}

refusedByDefault()
  .then(limitedWhenAllowed)
  .then(countedPerWindow)
  .then(common.mustCall());
