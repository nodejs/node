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

// Batched HTTPS servers refuse renegotiation, which is deprecated.

common.expectWarning({
  ExperimentalWarning:
    'https.createServer() batched option is an experimental feature and ' +
    'might change at any time',
  // The client below asks for a renegotiation.
  DeprecationWarning: [
    'TLS renegotiation is deprecated. Only clients setting ' +
    "allowRenegotiation to accept a server's request will remain supported.",
    'DEP0213',
  ],
});

// Renegotiation as a protocol feature was dropped after TLS1.2.
tls.DEFAULT_MAX_VERSION = 'TLSv1.2';

const tlsOptions = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

assert.throws(() => https.createServer({
  batched: true,
  ...tlsOptions,
  allowRenegotiation: 'yes',
}), { code: 'ERR_INVALID_ARG_TYPE' });

assert.throws(() => https.createServer({
  batched: true,
  ...tlsOptions,
  allowRenegotiation: true,
}), { code: 'ERR_TLS_RENEGOTIATION_UNSUPPORTED' });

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

async function refused() {
  const handler = common.mustCall((req, res) => res.end('ok'));
  const { server, port } = await start({ allowRenegotiation: false }, handler);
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

refused().then(common.mustCall());
