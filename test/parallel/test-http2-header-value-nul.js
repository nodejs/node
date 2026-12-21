'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const { duplexPair } = require('stream');

const invalidValues = [
  'a\0b',
  'a\0\x06',
  '\0',
  'a\u0100b',
  'a\u0100\x06',
  '\u0200',
  '\uff00',
];

const server = http2.createServer();
server.on('stream', common.mustCall((stream, headers) => {
  assert.strictEqual(headers[':path'], '/ok');
  assert.strictEqual(headers['x-secret'], 'valid');
  assert.deepStrictEqual(headers[http2.sensitiveHeaders], ['x-secret']);

  for (const val of invalidValues) {
    assert.throws(() => {
      stream.respond({ ':status': 200, 'x-bad': val });
    }, { code: 'ERR_INVALID_CHAR' });

    assert.throws(() => {
      stream.respond({
        ':status': 200,
        'x-bad': val,
        [http2.sensitiveHeaders]: ['x-bad'],
      });
    }, { code: 'ERR_INVALID_CHAR' });
  }

  stream.respond({
    ':status': 200,
    'x-reply-secret': 'keep-private',
    [http2.sensitiveHeaders]: ['x-reply-secret'],
  });
  stream.end('ok');
}));

const [clientSide, serverSide] = duplexPair();
server.emit('connection', serverSide);

const client = http2.connect('http://localhost:80', {
  createConnection: common.mustCall(() => clientSide),
});

for (const val of invalidValues) {
  // Regular header value
  assert.throws(() => {
    client.request({ ':path': '/', 'x-bad': val });
  }, { code: 'ERR_INVALID_CHAR' });

  // Pseudo-header value
  assert.throws(() => {
    client.request({ ':path': `/${val}` });
  }, { code: 'ERR_INVALID_CHAR' });

  // Array header value
  assert.throws(() => {
    client.request({ ':path': '/', 'x-arr': ['ok', val] });
  }, { code: 'ERR_INVALID_CHAR' });

  // Sensitive (never-index) header value
  assert.throws(() => {
    client.request({
      ':path': '/',
      'x-secret': val,
      [http2.sensitiveHeaders]: ['x-secret'],
    });
  }, { code: 'ERR_INVALID_CHAR' });

  // Raw headers array format
  assert.throws(() => {
    const raw = [':path', '/', 'x-bad', val];
    raw[http2.sensitiveHeaders] = ['x-bad'];
    client.request(raw);
  }, { code: 'ERR_INVALID_CHAR' });
}

// Verify valid request with sensitiveHeaders still succeeds cleanly.
const req = client.request({
  ':path': '/ok',
  'x-secret': 'valid',
  [http2.sensitiveHeaders]: ['x-secret'],
});

req.on('response', common.mustCall((headers) => {
  assert.strictEqual(headers[':status'], 200);
  assert.strictEqual(headers['x-reply-secret'], 'keep-private');
  assert.deepStrictEqual(headers[http2.sensitiveHeaders], ['x-reply-secret']);
}));

let body = '';
req.setEncoding('utf8');
req.on('data', (chunk) => { body += chunk; });
req.on('end', common.mustCall(() => {
  assert.strictEqual(body, 'ok');
  client.close();
  clientSide.destroy();
}));
req.end();
