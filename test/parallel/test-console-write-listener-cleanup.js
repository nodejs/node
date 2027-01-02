'use strict';
require('../common');
const assert = require('node:assert');
const { Console } = require('node:console');
const { Writable } = require('node:stream');

const out = new Writable();
let callback;
out.write = (chunk, cb) => {
  callback = cb;
  return true;
};
const c = new Console(out);
c.log('first');
assert.strictEqual(out.listenerCount('error'), 0);

// A custom stream can signal success without passing an explicit null.
callback();
c.log('second');
callback(null);
assert.strictEqual(out.listenerCount('error'), 0);
const err = new Error('unrelated error');
assert.throws(() => out.emit('error', err), err);
