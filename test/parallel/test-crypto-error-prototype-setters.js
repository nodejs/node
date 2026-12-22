'use strict';

// Errors decorated with OpenSSL details (library, function, reason, code),
// TLS handshake errors and certificate verification errors must get those
// properties as own data properties, without running setters for those
// names found on the prototype chain.
//
// Some errors created in JavaScript along the way (such as ECONNRESET)
// assign these names normally, so the setters record which object they
// were called on and then define the property, and the test checks that
// the errors created by the bindings were never passed to a setter.

const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const crypto = require('crypto');
const net = require('net');
const tls = require('tls');
const fixtures = require('../common/fixtures');
const { untrustedLeafErrorCode } = require('../common/tls');

const viaSetter = new WeakSet();
const names = ['code', 'library', 'function', 'reason'];
for (const name of names) {
  // eslint-disable-next-line accessor-pairs
  Object.defineProperty(Error.prototype, name, {
    __proto__: null,
    set(value) {
      viaSetter.add(this);
      Object.defineProperty(this, name, {
        __proto__: null,
        value,
        writable: true,
        enumerable: true,
        configurable: true,
      });
    },
    configurable: true,
  });
}

function assertOwn(err, ...props) {
  assert.ok(!viaSetter.has(err), 'a prototype setter was called');
  for (const name of props) {
    assert.ok(Object.hasOwn(err, name), `missing own property ${name}`);
  }
}

// OpenSSL error decoration.
assert.throws(() => crypto.createPrivateKey('not a key'), (err) => {
  assertOwn(err, 'code');
  assert.match(err.code, /^ERR_OSSL_/);
  return true;
});

// TLS handshake error: the server does not speak TLS.
{
  const server = net.createServer((socket) => {
    socket.end('HTTP/1.1 400 Bad Request\r\n\r\n');
  });
  server.listen(0, common.mustCall(() => {
    const client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
    });
    client.on('error', common.mustCall((err) => {
      assertOwn(err, 'code', 'library', 'reason');
      assert.match(err.code, /^ERR_SSL_/);
      server.close();
    }));
  }));
}

// Certificate verification error: the server's CA is not trusted.
{
  const server = tls.createServer({
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
  }, (socket) => socket.destroy());
  server.on('tlsClientError', () => {});
  server.listen(0, common.mustCall(() => {
    const client = tls.connect({ port: server.address().port });
    client.on('error', common.mustCall((err) => {
      assertOwn(err, 'code');
      assert.strictEqual(err.code, untrustedLeafErrorCode);
      server.close();
    }));
  }));
}
