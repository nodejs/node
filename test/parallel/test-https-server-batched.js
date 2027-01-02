'use strict';
const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const { once } = require('events');
const https = require('https');
const net = require('net');
const tls = require('tls');
const { Duplex } = require('stream');
const fixtures = require('../common/fixtures');
const { untrustedLeafErrorCode } = require('../common/tls');

common.expectWarning('ExperimentalWarning',
                     'https.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

const tlsOptions = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

async function start(handler) {
  const server = https.createServer({ batched: true, ...tlsOptions }, handler);
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  return { server, port: server.address().port };
}

function stop(server) {
  return new Promise((resolve) => {
    server.closeAllConnections();
    server.close(resolve);
  });
}

function request(port, agent, path, method = 'GET', body) {
  return new Promise((resolve, reject) => {
    const req = https.request({
      host: '127.0.0.1',
      port,
      path,
      method,
      agent,
      rejectUnauthorized: false,
    }, (res) => {
      let data = '';
      res.setEncoding('latin1');
      res.on('data', (chunk) => { data += chunk; });
      res.on('end', () => resolve({ res, data, reused: req.reusedSocket }));
    });
    req.on('error', reject);
    req.end(body);
  });
}

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('serves requests over TLS with keep-alive', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.socket.encrypted, true);
    res.setHeader('Content-Type', 'text/plain');
    res.end(`hello ${req.url}`);
  }, 3));
  const agent = new https.Agent({ keepAlive: true });
  for (const [i, path] of ['/a', '/b', '/c'].entries()) {
    const { res, data, reused } = await request(port, agent, path);
    assert.strictEqual(res.statusCode, 200);
    assert.strictEqual(data, `hello ${path}`);
    assert.strictEqual(reused, i > 0);
  }
  agent.destroy();
  await stop(server);
});

test('streams large request and response bodies', async () => {
  const size = 2 * 1024 * 1024;
  const { server, port } = await start(common.mustCall((req, res) => {
    let received = 0;
    req.on('data', (chunk) => { received += chunk.length; });
    req.on('end', () => res.end(Buffer.alloc(received, 'y')));
  }));
  const { data } = await request(port, undefined, '/', 'POST',
                                 Buffer.alloc(size, 'x'));
  assert.strictEqual(data.length, size);
  assert.strictEqual(data, 'y'.repeat(size));
  await stop(server);
});

test('selects http/1.1 with ALPN', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  const socket = tls.connect({
    port,
    host: '127.0.0.1',
    rejectUnauthorized: false,
    ALPNProtocols: ['h2', 'http/1.1'],
  });
  await new Promise((resolve) => socket.on('secureConnect', resolve));
  assert.strictEqual(socket.alpnProtocol, 'http/1.1');
  socket.end('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  let text = '';
  socket.setEncoding('latin1');
  socket.on('data', (chunk) => { text += chunk; });
  await new Promise((resolve) => socket.on('close', resolve));
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  assert.match(text, /\r\n\r\nok$/);
  await stop(server);
});

test('reports the cipher and protocol like tls.TLSSocket', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(JSON.stringify({
      cipher: req.socket.getCipher(),
      protocol: req.socket.getProtocol(),
    }));
  }));
  const { actual, expected } = await new Promise((resolve, reject) => {
    https.get({
      host: '127.0.0.1',
      port,
      rejectUnauthorized: false,
    }, common.mustCall((res) => {
      const expected = {
        cipher: { ...res.socket.getCipher() },
        protocol: res.socket.getProtocol(),
      };
      let data = '';
      res.setEncoding('utf8');
      res.on('data', (chunk) => { data += chunk; });
      res.on('end', () => resolve({ actual: JSON.parse(data), expected }));
    })).on('error', reject);
  });
  assert.deepStrictEqual(actual, expected);
  await stop(server);
});

test('a client going away aborts the request in flight', async () => {
  const { promise, resolve } = Promise.withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    req.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }));
    res.on('close', common.mustCall(resolve));
    res.write('partial');
  }));
  const socket = tls.connect({ port, host: '127.0.0.1', rejectUnauthorized: false });
  socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
  socket.on('data', common.mustCall(() => socket.destroy()));
  await promise;
  await stop(server);
});

test('plaintext and garbage on the TLS port close the connection', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('alive');
  }));
  for (const payload of ['GET / HTTP/1.1\r\nHost: x\r\n\r\n', 'x'.repeat(100)]) {
    await new Promise((resolve) => {
      const socket = net.connect(port, '127.0.0.1', () => socket.write(payload));
      socket.on('error', () => {});
      socket.on('close', resolve);
      socket.resume();
    });
  }
  // The server still works.
  const { data } = await request(port, undefined, '/');
  assert.strictEqual(data, 'alive');
  await stop(server);
});

test('upgrades hand over a stream of the TLS connection', async () => {
  const { server, port } = await start(common.mustNotCall());
  server.on('upgrade', common.mustCall((req, stream, head) => {
    assert.strictEqual(req.headers.upgrade, 'echo');
    assert.strictEqual(stream.encrypted, true);
    stream.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: echo\r\n' +
                 'Connection: Upgrade\r\n\r\n');
    if (head.length > 0) stream.write(head);
    stream.on('data', (data) => stream.write(data));
    stream.on('end', () => stream.end());
  }));
  const socket = tls.connect({ port, host: '127.0.0.1', rejectUnauthorized: false });
  socket.write('GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n' +
               'Connection: Upgrade\r\n\r\nearly');
  let text = '';
  socket.setEncoding('latin1');
  socket.on('data', (chunk) => {
    text += chunk;
    if (text.endsWith('early')) socket.write('later');
    if (text.endsWith('later')) socket.end();
  });
  await new Promise((resolve) => socket.on('close', resolve));
  assert.match(text, /^HTTP\/1\.1 101 Switching Protocols\r\n/);
  assert.match(text, /\r\n\r\nearlylater$/);
  await stop(server);
});

test('a shared secureContext is rejected', () => {
  assert.throws(() => https.createServer({
    batched: true,
    secureContext: tls.createSecureContext(tlsOptions),
  }), { code: 'ERR_INVALID_ARG_VALUE' });
});

// Connects with TLS, sends one request and resolves with what was negotiated
// and the response body.
function tlsRequest(port, options = {}) {
  return new Promise((resolve, reject) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
      ...options,
    }, () => {
      const cn = socket.getPeerCertificate().subject.CN;
      const alpn = socket.alpnProtocol;
      socket.end('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
      let text = '';
      socket.setEncoding('latin1');
      socket.on('data', (chunk) => { text += chunk; });
      socket.on('close', () => resolve({
        cn, alpn, body: text.slice(text.indexOf('\r\n\r\n') + 4),
      }));
    });
    socket.on('error', reject);
  });
}

test('servers and sockets pass the https and tls checks', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.ok(req.socket instanceof tls.TLSSocket);
    res.end('ok');
  }));
  assert.ok(server instanceof https.Server);
  assert.ok(server instanceof tls.Server);
  server.on('secureConnection', common.mustCall((socket) => {
    assert.ok(socket instanceof tls.TLSSocket);
    assert.strictEqual(socket._secureEstablished, true);
  }));
  assert.strictEqual((await tlsRequest(port)).body, 'ok');
  await stop(server);
});

test('picks certificates by server name', async () => {
  const handler = common.mustCall((req, res) => {
    res.end(`${req.socket.servername}`);
  }, 4);
  const { server, port } = await start(handler);
  server.addContext('three.example', {
    key: fixtures.readKey('agent3-key.pem'),
    cert: fixtures.readKey('agent3-cert.pem'),
  });
  assert.deepStrictEqual(await tlsRequest(port), {
    cn: 'agent1', alpn: false, body: 'false',
  });
  assert.deepStrictEqual(await tlsRequest(port, { servername: 'three.example' }), {
    cn: 'agent3', alpn: false, body: 'three.example',
  });
  await stop(server);

  const withCallback = https.createServer({
    batched: true,
    ...tlsOptions,
    SNICallback: common.mustCall((servername, callback) => {
      setImmediate(callback, null, tls.createSecureContext({
        key: fixtures.readKey('agent3-key.pem'),
        cert: fixtures.readKey('agent3-cert.pem'),
      }));
    }, 2),
  }, handler);
  await new Promise((resolve) => withCallback.listen(0, '127.0.0.1', resolve));
  const callbackPort = withCallback.address().port;
  for (const servername of ['a.example', 'b.example']) {
    const { cn, body } = await tlsRequest(callbackPort, { servername });
    assert.strictEqual(cn, 'agent3');
    assert.strictEqual(body, servername);
  }
  await stop(withCallback);
});

test('ALPNProtocols and ALPNCallback', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  assert.strictEqual(
    (await tlsRequest(port, { ALPNProtocols: ['h2', 'http/1.1'] })).alpn,
    'http/1.1');
  await assert.rejects(tlsRequest(port, { ALPNProtocols: ['h2'] }), {
    code: 'ERR_SSL_TLSV1_ALERT_NO_APPLICATION_PROTOCOL',
  });
  await stop(server);

  const withCallback = https.createServer({
    batched: true,
    ...tlsOptions,
    ALPNCallback: common.mustCall(({ protocols }) => protocols[1]),
  }, common.mustCall((req, res) => res.end('ok')));
  await new Promise((resolve) => withCallback.listen(0, '127.0.0.1', resolve));
  const { alpn } = await tlsRequest(withCallback.address().port,
                                    { ALPNProtocols: ['a', 'b'] });
  assert.strictEqual(alpn, 'b');
  await stop(withCallback);

  // No protocols to pick from: none is selected.
  const without = https.createServer({
    batched: true,
    ...tlsOptions,
    ALPNProtocols: [],
  }, common.mustCall((req, res) => res.end('ok')));
  await new Promise((resolve) => without.listen(0, '127.0.0.1', resolve));
  assert.strictEqual(
    (await tlsRequest(without.address().port,
                      { ALPNProtocols: ['http/1.1'] })).alpn,
    false);
  await stop(without);
});

test('keylog and tlsClientError', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.on('keylog', common.mustCallAtLeast((line, socket) => {
    assert.ok(Buffer.isBuffer(line));
    assert.ok(socket instanceof tls.TLSSocket);
  }));
  await tlsRequest(port);
  const { promise, resolve } = Promise.withResolvers();
  server.on('tlsClientError', common.mustCall((err, socket) => {
    assert.match(err.code, /^ERR_SSL_/);
    resolve();
  }));
  const socket = net.connect(port, '127.0.0.1', () => {
    socket.write('GET / HTTP/1.1\r\n\r\n');
  });
  socket.on('error', () => {});
  await promise;
  socket.destroy();
  await stop(server);
});

test('setSecureContext changes the certificate of new connections', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));
  assert.strictEqual((await tlsRequest(port)).cn, 'agent1');
  server.setSecureContext({
    key: fixtures.readKey('agent3-key.pem'),
    cert: fixtures.readKey('agent3-cert.pem'),
  });
  assert.strictEqual((await tlsRequest(port)).cn, 'agent3');
  await stop(server);
});

test('client certificates are verified and reported', async () => {
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    ca: [fixtures.readKey('ca1-cert.pem')],
    requestCert: true,
    rejectUnauthorized: false,
  }, common.mustCall((req, res) => {
    const socket = req.socket;
    const certificate = socket.getPeerCertificate();
    res.end(JSON.stringify({
      authorized: socket.authorized,
      authorizationError: socket.authorizationError,
      subject: certificate.subject?.CN,
      issuer: socket.getPeerCertificate(true).issuerCertificate?.subject.CN,
    }));
  }, 3));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const report = async (options) => JSON.parse(
    (await tlsRequest(port, options)).body);
  assert.deepStrictEqual(await report(tlsOptions), {
    authorized: true,
    authorizationError: null,
    subject: 'agent1',
    issuer: 'ca1',
  });
  // A certificate of another authority.
  assert.deepStrictEqual(await report({
    key: fixtures.readKey('agent3-key.pem'),
    cert: fixtures.readKey('agent3-cert.pem'),
  }), {
    authorized: false,
    authorizationError: untrustedLeafErrorCode,
    subject: 'agent3',
  });
  assert.deepStrictEqual(await report(), {
    authorized: false,
    authorizationError: 'UNABLE_TO_GET_ISSUER_CERT',
  });
  await stop(server);
});

test('servers that do not request certificates report none', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    const socket = req.socket;
    assert.strictEqual(socket.authorized, false);
    assert.strictEqual(socket.authorizationError, undefined);
    assert.deepStrictEqual(socket.getPeerCertificate(), {});
    assert.strictEqual(socket._secureEstablished, true);
    res.end('ok');
  }));
  assert.strictEqual((await tlsRequest(port)).body, 'ok');
  await stop(server);
});

test('resumed sessions are reported', async () => {
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    sessionTimeout: 60,
    ticketKeys: Buffer.alloc(48, 1),
  }, common.mustCall((req, res) => {
    res.end(String(req.socket.isSessionReused()));
  }, 2));
  assert.strictEqual(server.sessionTimeout, 60);
  assert.deepStrictEqual(server.ticketKeys, Buffer.alloc(48, 1));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const connect = (session) => new Promise((resolve, reject) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
      maxVersion: 'TLSv1.2',
      session,
    }, () => {
      socket.write('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
    });
    let text = '';
    let received;
    socket.on('session', (session) => { received = session; });
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { text += chunk; });
    socket.on('error', reject);
    socket.on('close', () => resolve({
      session: received,
      body: text.slice(text.indexOf('\r\n\r\n') + 4),
    }));
  });
  const first = await connect();
  assert.strictEqual(first.body, 'false');
  assert.strictEqual((await connect(first.session)).body, 'true');
  await stop(server);
});

test('contexts picked by server name are used elsewhere too', async () => {
  const shared = tls.createSecureContext({
    key: fixtures.readKey('agent3-key.pem'),
    cert: fixtures.readKey('agent3-cert.pem'),
  });
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.on('keylog', common.mustCallAtLeast());
  server.addContext('three.example', shared);

  // A TLS connection of another server that waits for its handshake while
  // the context is picked here.
  let accepted;
  const other = net.createServer(common.mustCall((socket) => {
    const secure = new tls.TLSSocket(socket, {
      isServer: true,
      secureContext: shared,
      ALPNProtocols: ['other'],
    });
    secure.on('secure', common.mustCall(() => secure.end(secure.alpnProtocol)));
    accepted();
  }));
  await new Promise((resolve) => other.listen(0, '127.0.0.1', resolve));
  const transport = net.connect(other.address().port, '127.0.0.1');
  await new Promise((resolve) => { accepted = resolve; });

  assert.deepStrictEqual(await tlsRequest(port, { servername: 'three.example' }), {
    cn: 'agent3', alpn: false, body: 'ok',
  });

  const client = tls.connect({
    socket: transport,
    rejectUnauthorized: false,
    ALPNProtocols: ['other'],
  });
  client.on('secureConnect', common.mustCall(() => {
    assert.strictEqual(client.getPeerCertificate().subject.CN, 'agent3');
    assert.strictEqual(client.alpnProtocol, 'other');
  }));
  let text = '';
  client.setEncoding('latin1');
  client.on('data', (chunk) => { text += chunk; });
  await new Promise((resolve) => client.on('close', resolve));
  assert.strictEqual(text, 'other');
  other.close();
  await stop(server);
});

test('contexts picked by server name bring their authorities', async () => {
  // agent1 is issued by CA1; agent3 and agent4 by CA2, which revoked agent4.
  const client = (name) => ({
    key: fixtures.readKey(`${name}-key.pem`),
    cert: fixtures.readKey(`${name}-cert.pem`),
  });
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    ca: fixtures.readKey('ca2-cert.pem'),
    requestCert: true,
  }, (req, res) => res.end(req.socket.getPeerCertificate().subject.CN));
  server.on('tlsClientError', () => {});
  server.addContext('crl.example', { crl: fixtures.readKey('ca2-crl.pem') });
  server.addContext('ca.example', { ca: fixtures.readKey('ca1-cert.pem') });
  server.addContext('none.example', { ciphers: 'DEFAULT' });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  // Resolves with the response body, empty when the server ends the
  // connection first.
  const attempt = (servername, name) =>
    tlsRequest(port, { servername, ...client(name) })
      .then(({ body }) => body, () => '');

  for (const [servername, name, accepted] of [
    ['other.example', 'agent3', true],
    ['other.example', 'agent4', true],
    ['other.example', 'agent1', false],
    // A list of revoked certificates is added to the authorities.
    ['crl.example', 'agent3', true],
    ['crl.example', 'agent4', false],
    ['crl.example', 'agent1', false],
    // Authorities replace those of the server.
    ['ca.example', 'agent1', true],
    ['ca.example', 'agent3', false],
    ['none.example', 'agent3', true],
    ['none.example', 'agent1', false],
  ]) {
    assert.strictEqual(await attempt(servername, name), accepted ? name : '',
                       `${servername}: ${name}`);
  }
  // The certificate of the server is kept.
  assert.deepStrictEqual(
    await tlsRequest(port, { servername: 'ca.example', ...client('agent1') }),
    { cn: 'agent1', alpn: false, body: 'agent1' });
  await stop(server);
});

test('contexts picked by server name compress their certificates', async () => {
  const [algorithm] = tls.getCertificateCompressionAlgorithms();
  // Not every OpenSSL build compresses certificates.
  if (algorithm === undefined) return;
  // The certificates need not be a chain: they are only sent.
  const cert = Buffer.concat(Array(20).fill(tlsOptions.cert));
  const { server, port } = await start(common.mustNotCall());
  server.addContext('plain.example', { key: tlsOptions.key, cert });
  server.addContext('compressed.example', {
    key: tlsOptions.key,
    cert,
    certificateCompression: [algorithm],
  });
  // Resolves with the size of the handshake messages of the server.
  const handshake = (servername) => new Promise((resolve) => {
    const transport = net.connect(port, '127.0.0.1');
    const socket = tls.connect({
      socket: transport,
      servername,
      rejectUnauthorized: false,
      minVersion: 'TLSv1.3',
      certificateCompression: [algorithm],
    }, () => {
      resolve(transport.bytesRead);
      socket.destroy();
    });
  });
  const plain = await handshake('plain.example');
  const compressed = await handshake('compressed.example');
  assert.ok(compressed < plain / 2, `${compressed} bytes, ${plain} bytes`);
  await stop(server);
});

test('server names without a context get the default certificate', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(`${req.socket.servername}`);
  }));
  server.addContext('three.example', {
    key: fixtures.readKey('agent3-key.pem'),
    cert: fixtures.readKey('agent3-cert.pem'),
  });
  assert.deepStrictEqual(await tlsRequest(port, { servername: 'other.example' }), {
    cn: 'agent1', alpn: false, body: 'other.example',
  });
  await stop(server);
});

test('SNICallback and ALPNCallback errors are tlsClientErrors', async () => {
  const sniError = new Error('no context');
  const withSni = https.createServer({
    batched: true,
    ...tlsOptions,
    SNICallback: common.mustCall((servername, callback) => callback(sniError)),
  }, common.mustNotCall());
  withSni.on('tlsClientError', common.mustCall((err, socket) => {
    assert.strictEqual(err, sniError);
    assert.ok(socket instanceof tls.TLSSocket);
    // Like a TLSSocket whose handshake is not done.
    assert.strictEqual(socket.servername, null);
  }));
  await new Promise((resolve) => withSni.listen(0, '127.0.0.1', resolve));
  await assert.rejects(tlsRequest(withSni.address().port,
                                  { servername: 'a.example' }),
                       { code: 'ECONNRESET' });
  await stop(withSni);

  const invalid = https.createServer({
    batched: true,
    ...tlsOptions,
    SNICallback: common.mustCall((servername, callback) => callback(null, {})),
  }, common.mustNotCall());
  invalid.on('tlsClientError', common.mustCall((err) => {
    assert.strictEqual(err.name, 'TypeError');
    assert.strictEqual(err.message, 'Invalid SNI context');
  }));
  await new Promise((resolve) => invalid.listen(0, '127.0.0.1', resolve));
  await assert.rejects(tlsRequest(invalid.address().port,
                                  { servername: 'a.example' }),
                       { code: 'ECONNRESET' });
  await stop(invalid);

  const withAlpn = https.createServer({
    batched: true,
    ...tlsOptions,
    ALPNCallback: common.mustCall(() => 'not-offered'),
  }, common.mustNotCall());
  withAlpn.on('tlsClientError', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_TLS_ALPN_CALLBACK_INVALID_RESULT');
  }));
  await new Promise((resolve) => withAlpn.listen(0, '127.0.0.1', resolve));
  await assert.rejects(tlsRequest(withAlpn.address().port,
                                  { ALPNProtocols: ['a', 'b'] }),
                       { code: 'ERR_SSL_TLSV1_ALERT_NO_APPLICATION_PROTOCOL' });
  await stop(withAlpn);

  assert.throws(() => https.createServer({
    batched: true,
    ...tlsOptions,
    ALPNCallback: common.mustNotCall(),
    ALPNProtocols: ['http/1.1'],
  }), { code: 'ERR_TLS_ALPN_CALLBACK_WITH_PROTOCOLS' });
});

test('handshakes that stall or break are tlsClientErrors', async () => {
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    handshakeTimeout: 50,
  }, common.mustNotCall());
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const nextError = common.mustCall(() => new Promise((resolve) => {
    server.once('tlsClientError', common.mustCall(resolve));
  }), 2);

  let error = nextError();
  const idle = net.connect(port, '127.0.0.1');
  idle.on('error', () => {});
  const closed = new Promise((resolve) => idle.on('close', resolve));
  assert.strictEqual((await error).code, 'ERR_TLS_HANDSHAKE_TIMEOUT');
  // The server closes the connection.
  await closed;

  error = nextError();
  const broken = net.connect(port, '127.0.0.1', () => {
    // The start of a TLS record, then nothing.
    broken.write(Buffer.from([0x16, 0x03, 0x01, 0x02, 0x00, 0x01]),
                 () => broken.destroy());
  });
  broken.on('error', () => {});
  const err = await error;
  assert.strictEqual(err.code, 'ECONNRESET');
  assert.strictEqual(err.message, 'socket hang up');
  await stop(server);
});

test('clients without an accepted certificate are refused', async () => {
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    ca: [fixtures.readKey('ca1-cert.pem')],
    requestCert: true,
  }, common.mustCall((req, res) => {
    res.end(`${req.socket.authorized}`);
  }));
  // Only the accepted client gets this far.
  server.on('secureConnection', common.mustCall());
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const nextError = common.mustCall(() => new Promise((resolve) => {
    server.once('tlsClientError', common.mustCall((err, socket) => {
      assert.ok(socket instanceof tls.TLSSocket);
      resolve(err);
    }));
  }), 2);
  // Resolves with the response body, empty when the server ends the
  // connection first.
  const attempt = (options) => tlsRequest(port, options)
    .then(({ body }) => body, () => '');

  assert.strictEqual(await attempt(tlsOptions), 'true');

  // A certificate of another authority.
  let error = nextError();
  assert.strictEqual(await attempt({
    key: fixtures.readKey('agent3-key.pem'),
    cert: fixtures.readKey('agent3-cert.pem'),
  }), '');
  let err = await error;
  assert.strictEqual(err.code, 'ECONNRESET');
  assert.strictEqual(err.message, 'socket hang up');

  // No certificate.
  error = nextError();
  assert.strictEqual(await attempt(), '');
  err = await error;
  assert.strictEqual(err.code, 'ERR_SSL_PEER_DID_NOT_RETURN_A_CERTIFICATE');
  await stop(server);
});

test('sockets report the protocol selected with ALPN', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(JSON.stringify(req.socket.alpnProtocol));
  }, 2));
  assert.strictEqual(
    (await tlsRequest(port, { ALPNProtocols: ['http/1.1'] })).body,
    '"http/1.1"');
  assert.strictEqual((await tlsRequest(port)).body, 'false');
  await stop(server);
});

test('the server timeout starts once the connection is secure', async () => {
  const { server, port } = await start(common.mustNotCall());
  server.setTimeout(50, common.mustCall((socket) => {
    assert.ok(socket instanceof tls.TLSSocket);
    assert.strictEqual(socket._secureEstablished, true);
    socket.destroy();
  }));
  await new Promise((resolve) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
    });
    socket.on('error', () => {});
    socket.on('close', resolve);
  });
  await stop(server);
});

test('a connection reset during the handshake is a tlsClientError', async () => {
  let transport;
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    // The handshake waits for a context that never comes, and what the
    // client sends in the meantime waits with it.
    SNICallback: common.mustCall(() => {
      transport.write('more', common.mustCall(async () => {
        assert.strictEqual((await request(port, false, '/')).data, 'ok');
        transport.resetAndDestroy();
      }));
    }),
  }, common.mustCall((req, res) => res.end('ok')));
  const error = new Promise((resolve) => {
    server.on('tlsClientError', common.mustCall(resolve));
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  transport = net.connect(port, '127.0.0.1');
  const socket = tls.connect({
    socket: transport,
    servername: 'a.example',
    rejectUnauthorized: false,
  });
  socket.on('error', () => {});
  const err = await error;
  assert.strictEqual(err.code, 'ECONNRESET');
  assert.strictEqual(err.message, 'socket hang up');
  await stop(server);
});

test('connections that end before the handshake starts are not errors', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.on('tlsClientError', common.mustNotCall());
  const connected = () => new Promise((resolve) => {
    const socket = net.connect(port, '127.0.0.1', () => resolve(socket));
    socket.on('error', () => {});
  });
  // The server answers the end of the stream with its own.
  const ended = await connected();
  ended.end();
  await new Promise((resolve) => ended.on('close', resolve));

  const reset = await connected();
  reset.resetAndDestroy();
  assert.strictEqual((await request(port, false, '/')).data, 'ok');
  await stop(server);
});

test('connections that break once they are secure just close', async () => {
  const { server, port } = await start(common.mustNotCall());
  server.on('tlsClientError', common.mustNotCall());
  const breaks = [
    (transport) => transport.resetAndDestroy(),
    // Not a TLS record.
    (transport) => transport.write(Buffer.alloc(64, 0xff)),
  ];
  for (const breakIt of breaks) {
    const transport = net.connect(port, '127.0.0.1');
    const closed = new Promise((resolve) => {
      server.once('secureConnection', common.mustCall((socket) => {
        socket.on('close', resolve);
        breakIt(transport);
      }));
    });
    const socket = tls.connect({ socket: transport, rejectUnauthorized: false });
    socket.on('error', () => {});
    await closed;
    transport.destroy();
  }
  await stop(server);
});

test('an alert during the handshake is a tlsClientError', async () => {
  const { server, port } = await start(common.mustNotCall());
  const error = new Promise((resolve) => {
    server.on('tlsClientError', common.mustCall(resolve));
  });
  const transport = net.connect(port, '127.0.0.1');
  transport.on('error', () => {});
  // The client side of the handshake, whose records go out as they are,
  // and which never sees the answer of the server.
  const wire = new Duplex({
    read() {},
    write(chunk, encoding, callback) { transport.write(chunk, callback); },
  });
  const socket = tls.connect({
    socket: wire,
    maxVersion: 'TLSv1.2',
    rejectUnauthorized: false,
  });
  socket.on('error', () => {});
  // A fatal unknown_ca alert in place of the rest of the handshake.
  transport.once('data', common.mustCall(() => {
    transport.write(Buffer.from([0x15, 0x03, 0x03, 0x00, 0x02, 0x02, 0x30]));
  }));
  assert.strictEqual((await error).code, 'ERR_SSL_TLSV1_ALERT_UNKNOWN_CA');
  transport.destroy();
  wire.destroy();
  await stop(server);
});

test('writes before the connection is secure wait for it', async () => {
  const { server, port } = await start(common.mustNotCall());
  server.on('connection', common.mustCall((socket) => {
    assert.strictEqual(socket.servername, null);
    socket.write('early');
  }));
  const socket = tls.connect({
    port,
    host: '127.0.0.1',
    rejectUnauthorized: false,
  });
  socket.setEncoding('latin1');
  const [data] = await once(socket, 'data');
  assert.strictEqual(data, 'early');
  socket.destroy();
  await stop(server);
});

test('a socket timeout set before the connection is secure is kept', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.setTimeout(1, common.mustNotCall());
  server.on('connection', common.mustCall((socket) => {
    socket.setTimeout(60_000);
  }));
  const closed = new Promise((resolve) => {
    server.on('secureConnection', common.mustCall((socket) => {
      socket.on('close', resolve);
    }));
  });
  assert.strictEqual((await tlsRequest(port)).body, 'ok');
  await closed;
  await stop(server);
});

test('only the handshake has a time limit until a connection is secure', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  server.on('tlsClientError', common.mustNotCall());
  let open = true;
  const stalled = net.connect(port, '127.0.0.1');
  stalled.on('error', () => {});
  stalled.on('close', () => { open = false; });
  // The server has accepted the first connection by now.
  assert.strictEqual((await request(port, false, '/')).data, 'ok');

  server.connectionsCheckingInterval = 1;
  server.headersTimeout = 1;
  server.requestTimeout = 1;
  // A request head that takes too long tells that connections were checked.
  const text = await new Promise((resolve) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
    }, () => socket.write('GET / HTTP/1.1\r\n'));
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('error', () => {});
    socket.on('close', () => resolve(received));
  });
  assert.match(text, /^HTTP\/1\.1 408 Request Timeout\r\n/);
  assert.strictEqual(open, true);
  stalled.destroy();
  await stop(server);
});

test('upgraded connections outlive the request timeouts', async () => {
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    headersTimeout: 50,
    requestTimeout: 50,
    connectionsCheckingInterval: 10,
  }, common.mustNotCall());
  server.on('upgrade', common.mustCall((req, stream) => {
    stream.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: echo\r\n' +
                 'Connection: Upgrade\r\n\r\n');
    stream.pipe(stream);
  }));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const connect = () => new Promise((resolve) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
    }, () => resolve(socket));
    socket.setEncoding('latin1');
  });
  const read = (socket, end) => new Promise((resolve) => {
    let text = '';
    socket.on('data', function ondata(chunk) {
      text += chunk;
      if (!text.endsWith(end)) return;
      socket.removeListener('data', ondata);
      resolve(text);
    });
  });

  const upgraded = await connect();
  upgraded.write('GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n' +
                 'Connection: Upgrade\r\n\r\n');
  assert.match(await read(upgraded, '\r\n\r\n'),
               /^HTTP\/1\.1 101 Switching Protocols\r\n/);

  // A request that never completes times out in the meantime.
  const stalled = await connect();
  stalled.write('GET / HTTP/1.1\r\nHost: x\r\n');
  assert.match(await read(stalled, '\r\n\r\n'),
               /^HTTP\/1\.1 408 Request Timeout\r\n/);
  stalled.destroy();

  upgraded.write('still here');
  assert.strictEqual(await read(upgraded, 'still here'), 'still here');
  upgraded.destroy();
  await stop(server);
});

test('what the transport does not implement fails loudly', async () => {
  for (const [name, value] of [
    ['pskCallback', () => {}],
    ['pskIdentityHint', 'hint'],
  ]) {
    assert.throws(() => https.createServer({
      batched: true,
      ...tlsOptions,
      [name]: value,
    }), { code: 'ERR_INVALID_ARG_VALUE' });
  }
  const { server, port } = await start(common.mustCall((req, res) => {
    for (const method of [
      'exportKeyingMaterial', 'getCertificate', 'getSession', 'renegotiate',
      'setMaxSendFragment',
    ]) {
      assert.throws(() => req.socket[method](), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
        message: `The ${method} method is not implemented`,
      });
    }
    res.end('ok');
  }));
  for (const event of ['newSession', 'resumeSession', 'OCSPRequest']) {
    assert.throws(() => server.on(event, common.mustNotCall()),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.strictEqual(server.listenerCount(event), 0);
  }
  // Raw sockets would need the TLS handling of tls.Server first.
  assert.throws(() => server.emit('connection', new net.Socket()),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.strictEqual((await tlsRequest(port)).body, 'ok');
  await stop(server);
});

// Sends a request for `path` and resolves with the socket once the request
// is written. Nothing of the response is read yet.
function slowClient(port, path) {
  return new Promise((resolve) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
    });
    socket.write(`GET ${path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n`,
                 () => resolve(socket));
  });
}

// Resolves with the body of the response `socket` receives.
async function readBody(socket) {
  const chunks = [];
  socket.on('data', (chunk) => chunks.push(chunk));
  await once(socket, 'close');
  const response = Buffer.concat(chunks);
  return response.subarray(response.indexOf('\r\n\r\n') + 4);
}

test('large responses reach clients that read them late', async () => {
  const large = Buffer.alloc(8 * 1024 * 1024);
  for (let i = 0; i < large.length; i++) large[i] = (i * 31) % 251;
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/large') {
      res.end(large);
    } else if (req.url === '/pieces') {
      // Short and long writes share TLS records.
      res.setHeader('Content-Length', 3 * 100 + large.length);
      for (let i = 0; i < 100; i++) res.write('abc');
      res.end(large);
    } else {
      res.end('ok');
    }
  }, 4));
  for (const path of ['/large', '/pieces']) {
    const socket = await slowClient(port, path);
    // The server has answered as much as the client lets it by now.
    assert.strictEqual((await tlsRequest(port)).body, 'ok');
    const body = await readBody(socket);
    const prefix = path === '/pieces' ? 300 : 0;
    assert.strictEqual(body.length, prefix + large.length);
    assert.strictEqual(body.subarray(0, prefix).toString(),
                       'abc'.repeat(prefix / 3));
    assert.strictEqual(Buffer.compare(body.subarray(prefix), large), 0);
  }
  await stop(server);
});

test('what a client sends during a server name lookup is bounded', async () => {
  let transport;
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    SNICallback: common.mustCall((servername, callback) => {
      // Much more than the server reads while the handshake waits.
      transport.write(Buffer.alloc(1024 * 1024), common.mustCall(async () => {
        assert.strictEqual((await tlsRequest(port)).body, 'ok');
        callback(null, null);
      }));
    }),
  }, common.mustCall((req, res) => res.end('ok')));
  const error = new Promise((resolve) => {
    server.on('tlsClientError', common.mustCall(resolve));
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  transport = net.connect(port, '127.0.0.1');
  transport.on('error', () => {});
  const socket = tls.connect({
    socket: transport,
    servername: 'a.example',
    rejectUnauthorized: false,
  });
  socket.on('error', () => {});
  // The handshake goes on with what was sent, which is no TLS record.
  assert.match((await error).code, /^ERR_SSL_/);
  transport.destroy();
  await stop(server);
});

test('connections closed while ALPNCallback runs are gone', async () => {
  let ofServer;
  const server = https.createServer({
    batched: true,
    ...tlsOptions,
    ALPNCallback: common.mustCall(({ protocols }) => {
      // Runs before the handshake goes on.
      process.nextTick(() => ofServer.destroy());
      return protocols[0];
    }),
  }, common.mustNotCall());
  server.on('connection', common.mustCall((socket) => { ofServer = socket; }));
  server.on('secureConnection', common.mustNotCall());
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const socket = tls.connect({
    port: server.address().port,
    host: '127.0.0.1',
    ALPNProtocols: ['http/1.1'],
    rejectUnauthorized: false,
  }, common.mustNotCall());
  socket.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ECONNRESET');
  }));
  await new Promise((resolve) => socket.on('close', resolve));
  await stop(server);
});

(async () => {
  for (const { name, fn } of tests) {
    try {
      await fn();
    } catch (err) {
      err.message = `${name}: ${err.message}`;
      throw err;
    }
  }
})().then(common.mustCall());
