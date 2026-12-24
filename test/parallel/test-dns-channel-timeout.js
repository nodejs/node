'use strict';
const common = require('../common');
const assert = require('assert');
const dgram = require('dgram');
const dns = require('dns');

for (const ctor of [dns.Resolver, dns.promises.Resolver]) {
  for (const timeout of [null, true, false, '', '2']) {
    assert.throws(() => new ctor({ timeout }), {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
    });
  }

  for (const timeout of [-2, 4.2, 2 ** 31]) {
    assert.throws(() => new ctor({ timeout }), {
      code: 'ERR_OUT_OF_RANGE',
      name: 'RangeError',
    });
  }

  for (const timeout of [-1, 0, 1]) new ctor({ timeout });  // OK
}

// One attempt is enough to exercise the timeout without retry backoff.
for (const timeout of [0, 1, 2]) {
  const server = dgram.createSocket('udp4');
  server.bind(0, '127.0.0.1', common.mustCall(() => {
    const resolver = new dns.Resolver({ timeout, tries: 1 });
    resolver.setServers([`127.0.0.1:${server.address().port}`]);
    resolver.resolve4('nodejs.org', common.mustCall((err) => {
      assert.throws(() => { throw err; }, {
        code: 'ETIMEOUT',
        name: 'Error',
      });
      server.close();
    }));
  }));
}

for (const timeout of [0, 1, 2]) {
  const server = dgram.createSocket('udp4');
  server.bind(0, '127.0.0.1', common.mustCall(() => {
    const resolver = new dns.promises.Resolver({ timeout, tries: 1 });
    resolver.setServers([`127.0.0.1:${server.address().port}`]);
    resolver.resolve4('nodejs.org').catch(common.mustCall((err) => {
      assert.throws(() => { throw err; }, {
        code: 'ETIMEOUT',
        name: 'Error',
      });
      server.close();
    }));
  }));
}

// c-ares has MIN_TIMEOUT_MS=250 and MAX_TIMEOUT_MS=5000
for (const timeout of [250, 500, 1000, 1500]) {
  const server = dgram.createSocket('udp4');
  server.bind(0, '127.0.0.1', common.mustCall(() => {
    const resolver = new dns.promises.Resolver({
      timeout,
      tries: 1,
      maxTimeout: timeout,
    });
    resolver.setServers([`127.0.0.1:${server.address().port}`]);
    const start = Date.now();
    let immediate;
    resolver.resolve4('nodejs.org').catch(common.mustCall((err) => {
      clearTimeout(timer);
      clearImmediate(immediate);
      const elapsed = Date.now() - start;
      assert(elapsed > timeout - 100, `${timeout} ${elapsed}`);
      assert.throws(() => { throw err; }, {
        code: 'ETIMEOUT',
        name: 'Error',
      });
      server.close();
    }));
    // Don't put an upper bound on the elapsed time, a busy machine can exceed
    // any. Check that the query times out before a timer that is due 100 ms
    // later instead. DNS results are delivered from a native immediate, which
    // runs before this one if both timers expire in the same loop iteration.
    const timer = setTimeout(() => {
      immediate = setImmediate(common.mustNotCall(`${timeout} ms timeout is late`));
    }, timeout + 100);
  }));
}
