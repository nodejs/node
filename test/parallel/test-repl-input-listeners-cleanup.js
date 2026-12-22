'use strict';

const common = require('../common');
const assert = require('assert');
const repl = require('repl');
const { PassThrough } = require('stream');

common.skipIfInspectorDisabled();

// A closed REPL must not leave its 'end' listeners on the input stream.
for (const terminal of [true, false]) {
  const input = new PassThrough();
  const output = new PassThrough().resume();
  const endListeners = input.listenerCount('end');
  const server = repl.start({ input, output, terminal });
  assert.ok(input.listenerCount('end') > endListeners);
  server.on('exit', common.mustCall(() => {
    assert.strictEqual(input.listenerCount('end'), endListeners);
  }));
  server.close();
}

// The listener is also removed when the input property was changed.
for (const newInput of [new PassThrough(), null]) {
  const input = new PassThrough();
  const output = new PassThrough().resume();
  const endListeners = input.listenerCount('end');
  const server = repl.start({ input, output, terminal: false });
  server.on('exit', common.mustCall(() => {
    assert.strictEqual(input.listenerCount('end'), endListeners);
  }));
  server.pause();
  server.input = newInput;
  server.close();
}
