'use strict';

const common = require('../common');
const assert = require('assert');
const { listenerCount } = require('events');
const http = require('http');
const { PassThrough } = require('stream');

// Verify that omitting options.signal from the options passed to Agent and
// custom createConnection removes the key (does not merely set it to
// undefined), preserves own enumerable symbol keys, does not re-invoke
// getters, does not mutate the caller object, and keeps a null-prototype chain.

{
  // Custom Agent.addRequest with truthy signal, symbol key, and getter.
  const ac = new AbortController();
  const defaultAc = new AbortController();
  const sym = Symbol('customOption');
  let getterCalls = 0;

  const customAgent = {
    keepAlive: true,
    maxSockets: 10,
    addRequest: common.mustCall((req, opts) => {
      assert.strictEqual(Object.hasOwn(opts, 'signal'), false);
      assert.strictEqual('signal' in opts, false);
      assert.strictEqual(opts.signal, undefined);
      assert.strictEqual(
        ({ signal: defaultAc.signal, ...opts }).signal,
        defaultAc.signal,
      );
      assert.strictEqual(opts[sym], 'agent-sym');
      assert.strictEqual(opts.computed, 'from-getter');
      assert.strictEqual(opts.host, '127.0.0.1');
      assert.strictEqual(opts.port, 12345);
      assert.notStrictEqual(Object.getPrototypeOf(opts), Object.prototype);
      assert.strictEqual(
        Object.getPrototypeOf(Object.getPrototypeOf(opts)),
        null,
      );
      assert.strictEqual('toString' in opts, false);
      req.onSocket(new PassThrough());
    }),
  };

  const userOpts = {
    agent: customAgent,
    signal: ac.signal,
    headers: { 'x-test': '1' },
    [sym]: 'agent-sym',
    get computed() {
      getterCalls++;
      return 'from-getter';
    },
  };

  const req = new http.ClientRequest('http://127.0.0.1:12345/test', userOpts);
  assert.strictEqual(getterCalls, 1);
  assert.strictEqual(userOpts.signal, ac.signal);
  assert.strictEqual(listenerCount(ac.signal, 'abort'), 1);
  req.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ABORT_ERR');
  }));
  ac.abort();
}

{
  // Custom createConnection (no agent) with truthy signal and symbol key.
  const ac = new AbortController();
  const defaultAc = new AbortController();
  const sym = Symbol('ccOption');

  const req = new http.ClientRequest({
    hostname: '127.0.0.1',
    port: 12345,
    path: '/custom',
    signal: ac.signal,
    [sym]: 'cc-sym',
    createConnection: common.mustCall((opts) => {
      assert.strictEqual(Object.hasOwn(opts, 'signal'), false);
      assert.strictEqual('signal' in opts, false);
      assert.strictEqual(opts.signal, undefined);
      assert.strictEqual(
        ({ signal: defaultAc.signal, ...opts }).signal,
        defaultAc.signal,
      );
      assert.strictEqual(opts[sym], 'cc-sym');
      assert.strictEqual(opts.host, '127.0.0.1');
      assert.strictEqual(opts.port, 12345);
      return new PassThrough();
    }),
  });
  assert.strictEqual(listenerCount(ac.signal, 'abort'), 1);
  req.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ABORT_ERR');
  }));
  ac.abort();
}

{
  // Signal attached to a URL instance with 2-argument (url, cb) overload.
  const ac = new AbortController();
  const sym = Symbol('urlOption');
  const url = new URL('http://127.0.0.1:12345/from-url');
  url.signal = ac.signal;
  url[sym] = 'url-sym';
  url.agent = {
    keepAlive: true,
    maxSockets: 10,
    addRequest: common.mustCall((req, opts) => {
      assert.strictEqual(Object.hasOwn(opts, 'signal'), false);
      assert.strictEqual('signal' in opts, false);
      assert.strictEqual(opts[sym], 'url-sym');
      assert.notStrictEqual(Object.getPrototypeOf(opts), Object.prototype);
      assert.strictEqual('toString' in opts, false);
      req.onSocket(new PassThrough());
    }),
  };

  const req = new http.ClientRequest(url, () => {});
  assert.strictEqual(listenerCount(ac.signal, 'abort'), 1);
  req.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ABORT_ERR');
  }));
  ac.abort();
}

{
  // Own __proto__ property with truthy signal stays a data property.
  const ac = new AbortController();
  const customAgent = {
    keepAlive: true,
    maxSockets: 10,
    addRequest: common.mustCall((req, opts) => {
      assert.strictEqual(Object.hasOwn(opts, 'signal'), false);
      assert.strictEqual(Object.hasOwn(opts, '__proto__'), true);
      assert.strictEqual(
        Object.getOwnPropertyDescriptor(opts, '__proto__').value.polluted,
        true,
      );
      assert.strictEqual(opts.polluted, undefined);
      assert.notStrictEqual(Object.getPrototypeOf(opts), Object.prototype);
      assert.strictEqual(
        Object.getPrototypeOf(Object.getPrototypeOf(opts)),
        null,
      );
      assert.strictEqual('toString' in opts, false);
    }),
  };

  const userOpts = Object.defineProperty({
    hostname: '127.0.0.1',
    port: 12345,
    agent: customAgent,
    signal: ac.signal,
  }, '__proto__', {
    value: { polluted: true },
    enumerable: true,
  });

  const req = new http.ClientRequest(userOpts);
  req.destroy();
}

{
  // Explicit falsy signal: undefined keeps existing behavior (own property).
  const customAgent = {
    keepAlive: true,
    maxSockets: 10,
    addRequest: common.mustCall((req, opts) => {
      assert.strictEqual(Object.hasOwn(opts, 'signal'), true);
      assert.strictEqual(opts.signal, undefined);
    }),
  };

  const req = new http.ClientRequest({
    hostname: '127.0.0.1',
    port: 12345,
    agent: customAgent,
    signal: undefined,
  });
  req.destroy();
}
