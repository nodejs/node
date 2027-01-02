'use strict';

require('../common');
const assert = require('node:assert');
const { inspect, styleText } = require('node:util');

const originalLimit = Error.stackTraceLimit;
const expected = new Error('boom');

try {
  for (const limit of [0, 5]) {
    Error.stackTraceLimit = limit;

    const { proxy, revoke } = Proxy.revocable({}, {});
    revoke();
    assert.throws(() => queueMicrotask(proxy), TypeError);
    assert.strictEqual(Error.stackTraceLimit, limit);

    const invalidCallback = {
      get constructor() {
        throw expected;
      },
    };
    assert.throws(() => queueMicrotask(invalidCallback),
                  (err) => err === expected);
    assert.strictEqual(Error.stackTraceLimit, limit);

    const invalidFormat = {
      [inspect.custom]() {
        throw expected;
      },
    };
    assert.throws(() => styleText(invalidFormat, 'text'),
                  (err) => err === expected);
    assert.strictEqual(Error.stackTraceLimit, limit);

    assert.throws(() => queueMicrotask({}), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(Error.stackTraceLimit, limit);

    const stack = new Error('later').stack;
    assert.strictEqual(stack.includes('\n'), limit > 0);
  }
} finally {
  Error.stackTraceLimit = originalLimit;
}
