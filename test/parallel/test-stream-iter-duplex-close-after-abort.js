// Flags: --experimental-stream-iter
'use strict';

// DuplexChannel close() after abort(): if close() was called before abort(),
// later close() calls return the promise of the first close(), which rejected
// with the abort reason, or resolved if the writer had already closed. If
// close() was never called, close() after abort() resolves with undefined.

const common = require('../common');
const assert = require('assert');
const { duplex, text } = require('stream/iter');

(async () => {
  // close() pending when abort() is called.
  {
    const [a] = duplex();
    const reason = new Error('aborted');
    a.writer.writeSync('unread');
    const closing = a.close();
    await a.abort(reason);
    await assert.rejects(closing, reason);
    assert.strictEqual(a.close(), closing);
    assert.strictEqual(a[Symbol.asyncDispose](), closing);
  }

  // close() completed before abort(): later calls return its promise, which
  // has resolved.
  {
    const [a, b] = duplex();
    const closing = a.close();
    assert.strictEqual(await closing, undefined);
    await a.abort(new Error('late'));
    assert.strictEqual(a.close(), closing);
    assert.strictEqual(await a.close(), undefined);
    assert.strictEqual(await text(b.readable), '');
  }

  // close() never called: close() after abort() resolves with undefined.
  {
    const [a] = duplex();
    await a.abort(new Error('aborted'));
    const first = a.close();
    assert.strictEqual(await first, undefined);
    assert.strictEqual(await a.close(), undefined);
  }
})().then(common.mustCall());
