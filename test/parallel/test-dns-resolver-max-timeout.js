'use strict';
const common = require('../common');
const dnstools = require('../common/dns');
const dns = require('dns');
const assert = require('assert');
const dgram = require('dgram');

[
  -1,
  2 ** 31,
  1.1,
  NaN,
  {},
  [],
  null,
  function() {},
  Symbol(),
  true,
  Infinity,
].forEach((maxTimeout) => {
  assert.throws(() => {
    new dns.Resolver({ maxTimeout });
  }, /ERR_OUT_OF_RANGE|ERR_INVALID_ARG_TYPE/i);
});

const server = dgram.createSocket('udp4');
const nxdomain = 'nxdomain.org';
const domain = 'example.org';
const answers = [{ type: 'A', address: '1.2.3.4', ttl: 123, domain }];

server.on('message', common.mustCallAtLeast((msg, { address, port }) => {
  const parsed = dnstools.parseDNSPacket(msg);
  if (parsed.questions[0].domain === nxdomain) {
    return;
  }
  assert.strictEqual(parsed.questions[0].domain, domain);
  server.send(dnstools.writeDNSPacket({
    id: parsed.id,
    questions: parsed.questions,
    answers: answers,
  }), port, address);
}), 1);

server.bind(0, common.mustCall(async () => {
  const address = server.address();
  // Test if the Resolver works as before.
  const resolver = new dns.promises.Resolver({ timeout: 1000, tries: 1, maxTimeout: 1000 });
  resolver.setServers([`127.0.0.1:${address.port}`]);
  const res = await resolver.resolveAny('example.org');
  assert.strictEqual(res.length, 1);
  assert.strictEqual(res.length, answers.length);
  assert.strictEqual(res[0].address, answers[0].address);

  // Test that maxTimeout is effective.
  // Without maxTimeout, the timeout will keep increasing when retrying.
  // Use enough tries that the doubling run cannot overlap the capped one.
  const timeout1 = await timeout(address, { timeout: 100, tries: 5 });
  // With maxTimeout, the timeout will always be 100 when retrying.
  const timeout2 = await timeout(address, { timeout: 100, tries: 5, maxTimeout: 100 });
  console.log(`timeout1: ${timeout1}, timeout2: ${timeout2}`);
  assert.strictEqual(timeout1 !== undefined && timeout2 !== undefined, true);
  assert.strictEqual(timeout1 > timeout2, true);

  // maxTimeout also caps the first try. Don't put an upper bound on the elapsed
  // time, a busy machine can exceed any. Check that the query times out before a
  // 750 ms timer instead. DNS results are delivered from a native immediate,
  // which runs before this one if both timers expire in the same loop iteration.
  const query = timeout(address, { timeout: 1500, tries: 1, maxTimeout: 250 });
  let immediate;
  const timer = setTimeout(() => {
    immediate = setImmediate(common.mustNotCall('maxTimeout did not cap the first try'));
  }, 750);
  const timeout3 = await query;
  clearTimeout(timer);
  clearImmediate(immediate);
  assert.notStrictEqual(timeout3, undefined);
  server.close();
}));

async function timeout(address, options) {
  const start = Date.now();
  const resolver = new dns.promises.Resolver(options);
  resolver.setServers([`127.0.0.1:${address.port}`]);
  try {
    await resolver.resolveAny(nxdomain);
  } catch (e) {
    assert.strictEqual(e.code, 'ETIMEOUT');
    return Date.now() - start;
  }
}
