'use strict';
const common = require('../common');
const dnstools = require('../common/dns');
const dns = require('dns');
const assert = require('assert');
const dgram = require('dgram');

// The CNAME record comes first, so each TLSA record follows a non-TLSA
// answer. The TLSA result must still be a dense array.
const certData = [
  Buffer.alloc(32, 0xab),
  Buffer.alloc(32, 0xcd),
];

const answers = [
  { type: 'CNAME', value: 'alias.example.org', ttl: 60 },
  {
    type: 'TLSA',
    certUsage: 3,
    selector: 1,
    match: 1,
    data: certData[0],
    ttl: 60,
  },
  {
    type: 'TLSA',
    certUsage: 3,
    selector: 1,
    match: 1,
    data: certData[1],
    ttl: 60,
  },
];

const server = dgram.createSocket('udp4');

server.on('message', common.mustCall((msg, { address, port }) => {
  const parsed = dnstools.parseDNSPacket(msg);
  const domain = parsed.questions[0].domain;
  assert.strictEqual(domain, 'example.org');
  assert.strictEqual(parsed.questions[0].type, 'TLSA');

  server.send(dnstools.writeDNSPacket({
    id: parsed.id,
    questions: parsed.questions,
    answers: answers.map((answer) => ({ domain, ...answer })),
  }), port, address);
}));

server.bind(0, '127.0.0.1', common.mustCall(() => {
  const { port } = server.address();
  dns.setServers([`127.0.0.1:${port}`]);

  dns.resolveTlsa('example.org', common.mustSucceed((res) => {
    server.close();
    validateResults(res);
  }));
}));

function validateResults(res) {
  assert.ok(Array.isArray(res));
  assert.strictEqual(res.length, 2);
  assert.deepStrictEqual(Object.keys(res), ['0', '1']);
  res.forEach((record, i) => {
    assert.strictEqual(record.certUsage, 3);
    assert.strictEqual(record.selector, 1);
    assert.strictEqual(record.match, 1);
    assert.deepStrictEqual(Buffer.from(record.data), certData[i]);
  });
}
