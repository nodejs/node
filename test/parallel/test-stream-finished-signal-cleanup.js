// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('assert');
const { finished, PassThrough } = require('stream');
const { getAbortAlgorithmCount } = require('internal/abort_controller');

// The returned cleanup function must remove the listeners from the stream and
// from the signal.
{
  const controller = new AbortController();
  const { signal } = controller;
  const stream = new PassThrough();
  const cleanup = finished(stream, { signal }, common.mustNotCall());
  assert.strictEqual(getAbortAlgorithmCount(signal), 1);
  assert.strictEqual(stream.listenerCount('close'), 1);
  cleanup();
  assert.strictEqual(getAbortAlgorithmCount(signal), 0);
  assert.strictEqual(stream.listenerCount('close'), 0);
  // Calling it again is harmless, and the callback is no longer called.
  cleanup();
  controller.abort();
  stream.destroy();
}

// Aborting still works when cleanup was not called.
{
  const controller = new AbortController();
  finished(new PassThrough(), { signal: controller.signal }, common.mustCall((err) => {
    assert.strictEqual(err.name, 'AbortError');
  }));
  controller.abort();
}
