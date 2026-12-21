'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// RFC 9112 section 3.2: a server MUST respond with a 400 (Bad Request) to
// any HTTP/1.1 request that lacks a Host header and to any request that
// contains a Host header with an invalid field value.

function rawRequest(port, data) {
  return new Promise((resolve, reject) => {
    const socket = net.connect(port, '127.0.0.1', () => {
      socket.write(data);
    });
    let response = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { response += chunk; });
    socket.on('end', () => resolve(response));
    socket.on('error', reject);
  });
}

function request(version, hostHeaders) {
  return `GET / HTTP/${version}\r\n` +
         `${hostHeaders}` +
         'Connection: close\r\n\r\n';
}

function statusCode(response) {
  return Number(response.slice(9, 12));
}

async function withServer(options, done) {
  const hosts = [];
  let handled = 0;
  const server = http.createServer(options, (req, res) => {
    handled++;
    hosts.push(req.headers.host);
    res.end('ok');
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  try {
    await done(server.address().port, () => handled, hosts);
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

(async () => {
  await withServer({}, async (port, handled, hosts) => {
    const valid = [
      request('1.1', 'Host: example.com\r\n'),
      request('1.1', 'Host: example.com:8080\r\n'),
      request('1.1', 'Host: 127.0.0.1:1234\r\n'),
      request('1.1', 'Host: [::1]\r\n'),
      request('1.1', 'Host: [::1]:8080\r\n'),
      request('1.1', 'Host: [::1]:\r\n'),
      request('1.1', 'Host: [2001:DB8::1]\r\n'),
      request('1.1', 'Host: [::ffff:192.0.2.128]\r\n'),
      request('1.1', 'Host: [v1.fe80::a+en1]\r\n'),
      request('1.1', 'Host: [v1.foo_bar]\r\n'),
      request('1.1', 'Host: example.com.\r\n'),
      request('1.1', 'Host: my_service:8080\r\n'),
      request('1.1', 'Host: a.com,b.com\r\n'),
      request('1.1', 'Host: foo%20bar\r\n'),
      // The RFC grammar allows an empty port and any number of port digits.
      request('1.1', 'Host: example.com:\r\n'),
      request('1.1', 'Host: example.com:65536\r\n'),
      // An empty Host value is valid for authority-less targets.
      request('1.1', 'Host: \r\n'),
      request('1.0', ''),
      request('1.0', 'Host: example.com\r\n'),
      request('1.0', 'Host: \r\n'),
    ];
    for (const data of valid) {
      const response = await rawRequest(port, data);
      assert.strictEqual(statusCode(response), 200, JSON.stringify(data));
    }
    assert.strictEqual(handled(), valid.length);

    // A repeated Host header is accepted for now and the first one wins.
    for (const data of [
      request('1.1', 'Host: a.test\r\nHost: b.test\r\n'),
      request('1.1', 'Host: a.test\r\nHOST: b.test\r\n'),
      request('1.0', 'Host: a.test\r\nHost: b.test\r\n'),
    ]) {
      const response = await rawRequest(port, data);
      assert.strictEqual(statusCode(response), 200, JSON.stringify(data));
      assert.strictEqual(hosts[hosts.length - 1], 'a.test', JSON.stringify(data));
    }
    assert.strictEqual(handled(), valid.length + 3);

    const invalid = [
      request('1.1', ''),
      request('1.1', 'Host: :\r\n'),
      request('1.1', 'Host: :80\r\n'),
      request('1.1', 'Host: example.com:x@attacker.test\r\n'),
      request('1.1', 'Host: example.com:abc\r\n'),
      request('1.1', 'Host: example.com/path\r\n'),
      request('1.1', 'Host: exa mple.com\r\n'),
      request('1.1', 'Host: user@example.com\r\n'),
      request('1.1', 'Host: example.com:80:80\r\n'),
      request('1.1', 'Host: [::1\r\n'),
      request('1.1', 'Host: [::1]x\r\n'),
      request('1.1', 'Host: []\r\n'),
      request('1.1', 'Host: [a]\r\n'),
      request('1.1', 'Host: [1.2.3.4]\r\n'),
      request('1.1', 'Host: [::1::1]\r\n'),
      request('1.1', 'Host: [v.]\r\n'),
      request('1.1', 'Host: [v1.]\r\n'),
      request('1.1', 'Host: [fe80::1%25eth0]\r\n'),
      request('1.1', 'Host: example.com/\r\n'),
      request('1.1', 'Host: example.com?\r\n'),
      request('1.1', 'Host: example.com#\r\n'),
      request('1.1', 'Host: example.com\\\r\n'),
      request('1.1', 'Host: example.com/a/..\r\n'),
      request('1.1', 'Host: @example.com\r\n'),
      request('1.1', 'Host: //example.com\r\n'),
      request('1.1', 'Host: exa\tmple.com\r\n'),
      request('1.1', 'Host: foo%2\r\n'),
      request('1.1', 'Host: foo%GG\r\n'),
      request('1.0', 'Host: example.com:x@attacker.test\r\n'),
    ];
    for (const data of invalid) {
      const response = await rawRequest(port, data);
      assert.strictEqual(statusCode(response), 400, JSON.stringify(data));
      assert.match(response, /\r\nConnection: close\r\n/i);
    }
    assert.strictEqual(handled(), valid.length + 3);

    // An invalid value on a repeated Host header is rejected, even though
    // the first one is valid.
    const mixed = request('1.1', 'Host: good.com\r\nHost: evil@attacker.test/x\r\n');
    assert.strictEqual(statusCode(await rawRequest(port, mixed)), 400);
  });

  // 'relaxed' only relaxes header values, it does not skip this check.
  await withServer({ httpValidation: 'relaxed' }, async (port) => {
    const response = await rawRequest(port, request('1.1', 'Host: example.com/path\r\n'));
    assert.strictEqual(statusCode(response), 400);
  });

  // A lenient parser accepts invalid HTTP, so it accepts invalid Host values,
  // but HTTP/1.1 still requires a Host header.
  for (const options of [{ insecureHTTPParser: true },
                         { httpValidation: 'insecure' }]) {
    await withServer(options, async (port, handled) => {
      let response = await rawRequest(port, request('1.1', 'Host: example.com/path\r\n'));
      assert.strictEqual(statusCode(response), 200);
      response = await rawRequest(port, request('1.1', ''));
      assert.strictEqual(statusCode(response), 400);
      assert.strictEqual(handled(), 1);
    });
  }

  // Invalid Host headers are accepted when the option is off.
  await withServer({ requireHostHeader: false }, async (port, handled) => {
    for (const data of [
      request('1.1', ''),
      request('1.1', 'Host: exa mple.com\r\n'),
      request('1.1', 'Host: a.test\r\nHost: b.test\r\n'),
    ]) {
      const response = await rawRequest(port, data);
      assert.strictEqual(statusCode(response), 200, JSON.stringify(data));
    }
    assert.strictEqual(handled(), 3);
  });
})().then(common.mustCall());
