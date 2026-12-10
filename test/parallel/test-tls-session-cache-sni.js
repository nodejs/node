'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { once } = require('events');
const tls = require('tls');
const fixtures = require('../common/fixtures');

const { isBoringSSL } = require('../common/crypto');
const { SSL_OP_NO_TICKET } = require('crypto').constants;

const clientSessionPrefix = Buffer.from('\0nodejs:tls:session:1\0');
const serverSessionPrefix =
  Buffer.from('\0nodejs:tls:server-session:2\0');

function load(name) {
  return fixtures.readKey(name);
}

function connect(options) {
  return new Promise((resolve, reject) => {
    const socket = tls.connect(options);
    socket.once('secureConnect', () => resolve(socket));
    socket.once('error', reject);
    socket.resume();
  });
}

async function connectAndCaptureSession(options) {
  const socket = tls.connect(options);
  const sessionPromise = once(socket, 'session').then(([session]) => session);

  socket.resume();
  await once(socket, 'secureConnect');
  const session = await sessionPromise;
  assert(Buffer.isBuffer(session));
  await once(socket, 'close');
  return session;
}

function assertServerSessionIsRaw(socket) {
  const session = socket.getSession();
  assert(Buffer.isBuffer(session));
  assert.strictEqual(session[0], 0x30);
  assert.notDeepStrictEqual(
    session.subarray(0, clientSessionPrefix.length),
    clientSessionPrefix,
  );
}

const contexts = {
  'one.test': tls.createSecureContext({
    key: load('agent1-key.pem'),
    cert: load('agent1-cert.pem'),
    ca: load('ca1-cert.pem'),
    sessionIdContext: 'one.test',
  }),
  'two.test': tls.createSecureContext({
    key: load('agent3-key.pem'),
    cert: load('agent3-cert.pem'),
    ca: load('ca2-cert.pem'),
    sessionIdContext: 'two.test',
  }),
};

(async function() {
  const sessions = new Map();
  let connections = 0;
  const server = tls.createServer({
    key: load('agent1-key.pem'),
    cert: load('agent1-cert.pem'),
    ca: load('ca1-cert.pem'),
    requestCert: true,
    rejectUnauthorized: true,
    minVersion: 'TLSv1.2',
    maxVersion: 'TLSv1.2',
    secureOptions: SSL_OP_NO_TICKET,
  }, common.mustCall((socket) => {
    connections++;
    assert.strictEqual(socket.authorized, true);
    assertServerSessionIsRaw(socket);
    socket.end();
  }, 6));

  server.addContext('one.test', contexts['one.test']);
  server.addContext('two.test', contexts['two.test']);
  server.on('newSession', common.mustCallAtLeast((id, data, callback) => {
    assert.deepStrictEqual(
      data.subarray(0, serverSessionPrefix.length),
      serverSessionPrefix,
    );
    const servernameLength = data.readUInt16BE(serverSessionPrefix.length);
    const servernameStart = serverSessionPrefix.length + 2;
    const servername = data.toString(
      'utf8',
      servernameStart,
      servernameStart + servernameLength,
    );
    sessions.set(id.toString('hex'), {
      data,
      returnAsString: servername === '',
    });
    callback();
  }));
  server.on('resumeSession', common.mustCallAtLeast((id, callback) => {
    const stored = sessions.get(id.toString('hex'));
    if (stored === undefined) {
      callback(null, null);
    } else if (stored.returnAsString) {
      callback(null, stored.data.toString('latin1'));
    } else {
      callback(null, new Uint8Array(
        stored.data.buffer,
        stored.data.byteOffset,
        stored.data.byteLength,
      ));
    }
  }, 2));
  server.on('tlsClientError', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ECONNRESET');
  }));

  server.listen(0);
  await once(server, 'listening');

  try {
    const options = {
      host: '127.0.0.1',
      port: server.address().port,
      key: load('agent1-key.pem'),
      cert: load('agent1-cert.pem'),
      rejectUnauthorized: false,
      minVersion: 'TLSv1.2',
      maxVersion: 'TLSv1.2',
    };
    const session = await connectAndCaptureSession({
      ...options,
      servername: 'one.test',
    });

    const sameServer = await connect({
      ...options,
      servername: 'one.test',
      session,
    });
    assert.strictEqual(sameServer.isSessionReused(), true);
    await once(sameServer, 'close');

    const noServername = await connect({
      ...options,
      session,
    });
    assert.strictEqual(noServername.isSessionReused(), false);
    await once(noServername, 'close');

    const sessionWithoutServername = await connectAndCaptureSession(options);

    const sameServerWithoutServername = await connect({
      ...options,
      session: sessionWithoutServername,
    });
    assert.strictEqual(sameServerWithoutServername.isSessionReused(), true);
    await once(sameServerWithoutServername, 'close');

    const servername = await connect({
      ...options,
      servername: 'one.test',
      session: sessionWithoutServername,
    });
    assert.strictEqual(servername.isSessionReused(), false);
    await once(servername, 'close');

    await assert.rejects(connect({
      ...options,
      servername: 'two.test',
      session,
    }), { code: 'ECONNRESET' });
    assert.strictEqual(connections, 6);
  } finally {
    server.close();
    await once(server, 'close');
  }

  // TLS 1.3 tickets are unaffected. An SNI mismatch falls back to a full
  // authenticated handshake instead of resuming the ticket.
  const tls13TicketServer = tls.createServer({
    key: load('agent1-key.pem'),
    cert: load('agent1-cert.pem'),
    ca: load('ca1-cert.pem'),
    requestCert: true,
    rejectUnauthorized: true,
    minVersion: 'TLSv1.3',
    maxVersion: 'TLSv1.3',
  }, common.mustCall((socket) => {
    assert.strictEqual(socket.authorized, true);
    assertServerSessionIsRaw(socket);
    socket.end();
  }, 3));

  tls13TicketServer.addContext('one.test', contexts['one.test']);
  tls13TicketServer.addContext('two.test', tls.createSecureContext({
    key: load('agent3-key.pem'),
    cert: load('agent3-cert.pem'),
    ca: load('ca1-cert.pem'),
    sessionIdContext: 'two.test',
  }));
  tls13TicketServer.on(
    'newSession',
    common.mustCallAtLeast((id, data, callback) => {
      assert.deepStrictEqual(
        data.subarray(0, serverSessionPrefix.length),
        serverSessionPrefix,
      );
      callback();
    }, isBoringSSL ? 0 : 1),
  );

  tls13TicketServer.listen(0);
  await once(tls13TicketServer, 'listening');

  try {
    const options = {
      host: '127.0.0.1',
      port: tls13TicketServer.address().port,
      key: load('agent1-key.pem'),
      cert: load('agent1-cert.pem'),
      ca: [load('ca1-cert.pem'), load('ca2-cert.pem')],
      checkServerIdentity: () => undefined,
      minVersion: 'TLSv1.3',
      maxVersion: 'TLSv1.3',
    };
    const session = await connectAndCaptureSession({
      ...options,
      servername: 'one.test',
    });

    const resumed = await connect({
      ...options,
      servername: 'one.test',
      session,
    });
    assert.strictEqual(resumed.isSessionReused(), true);
    assert.strictEqual(resumed.authorized, true);
    await once(resumed, 'close');

    const mismatched = await connect({
      ...options,
      servername: 'two.test',
      session,
    });
    assert.strictEqual(mismatched.isSessionReused(), false);
    assert.strictEqual(mismatched.authorized, true);
    await once(mismatched, 'close');
  } finally {
    tls13TicketServer.close();
    await once(tls13TicketServer, 'close');
  }
})().then(common.mustCall());
