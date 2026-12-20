'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
if (!common.hasIPv6)
  common.skip('no IPv6 support');

const assert = require('assert');
const http2 = require('http2');

const server = http2.createServer((req, res) => {
  res.end(req.authority);
});

server.listen(0, '::1', common.mustCall(() => {
  const { port } = server.address();
  const expectedIPv6Authority = `[::1]:${port}`;
  const cases = [
    {
      client: http2.connect(`http://[::1]:${port}`),
      headers: { ':path': '/' },
      expected: expectedIPv6Authority,
    },
    {
      client: http2.connect(new URL(`http://[::1]:${port}`)),
      headers: { ':path': '/' },
      expected: expectedIPv6Authority,
    },
    {
      client: http2.connect(`http://[::1]:${port}`, {
        servername: 'example.com',
      }),
      headers: { ':path': '/' },
      expected: `example.com:${port}`,
    },
    {
      client: http2.connect(`http://[::1]:${port}`),
      headers: { ':path': '/', ':authority': 'custom.example' },
      expected: 'custom.example',
    },
  ];

  let remaining = cases.length;
  for (const { client, headers, expected } of cases) {
    const req = client.request(headers);
    let body = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, expected);
      client.close();
      if (--remaining === 0) {
        server.close();
      }
    }));
    req.end();
  }
}));
