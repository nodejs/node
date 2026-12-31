'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const fixtures = require('../common/fixtures');
const tls = require('tls');
const { once } = require('events');

const key = fixtures.readKey('agent1-key.pem');
const cert = fixtures.readKey('agent1-cert.pem');
const ca = fixtures.readKey('ca1-cert.pem');

async function waitForClose(socket) {
  if (!socket.closed)
    await once(socket, 'close');
}

async function captureSession(options, authorized) {
  const socket = tls.connect(options);
  const sessionPromise = once(socket, 'session').then(([session]) => session);

  socket.resume();
  await once(socket, 'secureConnect');
  assert.strictEqual(socket.authorized, authorized);
  assert.strictEqual(socket.isSessionReused(), false);

  const session = await sessionPromise;
  await waitForClose(socket);
  return session;
}

async function connect(options) {
  const socket = tls.connect(options);
  socket.resume();
  await once(socket, 'secureConnect');
  return socket;
}

async function testVersion(version) {
  let resumed = 0;
  const server = tls.createServer({
    key,
    cert,
    minVersion: version,
    maxVersion: version,
  }, (socket) => {
    if (socket.isSessionReused())
      resumed++;
    socket.end('ok');
  });

  server.listen(0);
  await once(server, 'listening');

  try {
    const baseOptions = {
      port: server.address().port,
      host: '127.0.0.1',
      servername: 'agent2',
      ca,
      minVersion: version,
      maxVersion: version,
    };
    const unauthorizedSession = await captureSession({
      ...baseOptions,
      rejectUnauthorized: false,
    }, false);

    const strictSocket = tls.connect({
      ...baseOptions,
      rejectUnauthorized: true,
      session: unauthorizedSession,
    });
    strictSocket.resume();
    const [error] = await once(strictSocket, 'error');
    assert.strictEqual(error.code, 'ERR_TLS_CERT_ALTNAME_INVALID');
    await waitForClose(strictSocket);
    assert.strictEqual(resumed, 0);

    const laxSocket = await connect({
      ...baseOptions,
      rejectUnauthorized: false,
      session: unauthorizedSession,
    });
    assert.strictEqual(laxSocket.isSessionReused(), true);
    // The resumed session keeps the state of the connection that created it.
    assert.strictEqual(laxSocket.authorized, false);
    assert.strictEqual(laxSocket.authorizationError,
                       'ERR_TLS_CERT_ALTNAME_INVALID');
    const resumedSession = laxSocket.getSession();
    await waitForClose(laxSocket);
    assert.strictEqual(resumed, 1);

    const strictResumedSocket = tls.connect({
      ...baseOptions,
      rejectUnauthorized: true,
      session: resumedSession,
    });
    strictResumedSocket.resume();
    const [resumedError] = await once(strictResumedSocket, 'error');
    assert.strictEqual(resumedError.code, 'ERR_TLS_CERT_ALTNAME_INVALID');
    assert.match(resumedError.message,
                 /Hostname\/IP does not match certificate's altnames/);
    await waitForClose(strictResumedSocket);
    assert.strictEqual(resumed, 1);

    // A custom checkServerIdentity must not authorize a resumed session
    // that was not authorized.
    const customSocket = await connect({
      ...baseOptions,
      rejectUnauthorized: false,
      checkServerIdentity: () => undefined,
      session: unauthorizedSession,
    });
    assert.strictEqual(customSocket.isSessionReused(), true);
    assert.strictEqual(customSocket.authorized, false);
    assert.strictEqual(customSocket.authorizationError,
                       'ERR_TLS_CERT_ALTNAME_INVALID');
    const customSession = customSocket.getSession();
    await waitForClose(customSocket);
    assert.strictEqual(resumed, 2);

    const strictCustomSocket = tls.connect({
      ...baseOptions,
      rejectUnauthorized: true,
      session: customSession,
    });
    strictCustomSocket.resume();
    const [customError] = await once(strictCustomSocket, 'error');
    assert.strictEqual(customError.code, 'ERR_TLS_CERT_ALTNAME_INVALID');
    assert.match(customError.message,
                 /Hostname\/IP does not match certificate's altnames/);
    await waitForClose(strictCustomSocket);
    assert.strictEqual(resumed, 2);

    const authorizedOptions = {
      ...baseOptions,
      servername: 'agent1',
      rejectUnauthorized: true,
    };
    const authorizedSession = await captureSession(authorizedOptions, true);
    const authorizedSocket = await connect({
      ...authorizedOptions,
      session: authorizedSession,
    });
    assert.strictEqual(authorizedSocket.isSessionReused(), true);
    assert.strictEqual(authorizedSocket.authorized, true);
    await waitForClose(authorizedSocket);
    assert.strictEqual(resumed, 3);
  } finally {
    server.close();
    await once(server, 'close');
  }
}

(async function() {
  await testVersion('TLSv1.2');
  await testVersion('TLSv1.3');
})().then(common.mustCall());
