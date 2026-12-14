'use strict';
require('../common');
const assert = require('node:assert');
const { Console } = require('node:console');
const { EventEmitter } = require('node:events');

const out = new EventEmitter();
const counts = [];
out.write = () => {
  counts.push(out.listenerCount('error'));
  out.emit('error', new Error('write failed'));
  // The listener must be gone before write() returns.
  counts.push(out.listenerCount('error'));
};

const c = new Console(out);
c.log('first');
c.log('second');
assert.deepStrictEqual(counts, [1, 0, 1, 0]);
